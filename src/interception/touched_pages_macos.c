// macOS stops a thread that touches an inaccessible page, and sends a message about it. A thread of ours answers it
// once the page is back. If the page isn't ours, the system goes on as usual, and sends the program a signal.
#include "../freezing/page_restoring.h"
#include "system_calls_macos.h"
#include "touched_pages.h"

#include <mach/mach.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/** What the kernel sends for EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, and what it wants back. */
#pragma pack(push, 4)
struct fault_message {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t thread, task;
  NDR_record_t format;
  exception_type_t type;
  mach_msg_type_number_t code_count;
  int64_t code, address;
  mach_msg_max_trailer_t trailer;
};
struct fault_answer {
  mach_msg_header_t header;
  NDR_record_t format;
  kern_return_t result;
};
/** The same for EXCEPTION_STATE | MACH_EXCEPTION_CODES, which is what JavaScriptCore asks for. */
struct state_message {
  mach_msg_header_t header;
  NDR_record_t format;
  exception_type_t type;
  mach_msg_type_number_t code_count;
  int64_t code, address;
  thread_state_flavor_t flavor;
  mach_msg_type_number_t count;
  natural_t state[THREAD_STATE_MAX];
};
struct state_answer {
  mach_msg_header_t header;
  NDR_record_t format;
  kern_return_t result;
  thread_state_flavor_t flavor;
  mach_msg_type_number_t count;
  natural_t state[THREAD_STATE_MAX];
  mach_msg_max_trailer_t trailer;
};
#pragma pack(pop)

static mach_port_t faults, server;
static uint64_t server_stack;
static struct {
  mach_port_t port, answers;
  thread_state_flavor_t flavor;
} program_handler; // the program's own

int is_our_thread(uint32_t thread) { return thread == server; }
uint64_t our_stack(void) { return server_stack; }
void pause_answers(void) { thread_suspend(server); }
void resume_answers(void) { thread_resume(server); }

kern_return_t our_thread_set_exception_ports(thread_act_t thread, exception_mask_t mask, mach_port_t port,
                                             exception_behavior_t behavior, thread_state_flavor_t flavor) {
  if ((mask & EXC_MASK_BAD_ACCESS) && behavior == (exception_behavior_t)(EXCEPTION_STATE | MACH_EXCEPTION_CODES)) {
    program_handler.flavor = flavor;
    __atomic_store_n(&program_handler.port, port, __ATOMIC_RELEASE);
    mask &= ~(exception_mask_t)EXC_MASK_BAD_ACCESS;
    if (!mask) return KERN_SUCCESS;
  }
  return thread_set_exception_ports(thread, mask, port, behavior, flavor);
}
/** Asks the program's own handler, and does what the kernel would do with its answer. */
static kern_return_t forward(const struct fault_message *message) {
  enum { STATE_MESSAGE = 2406 };
  static struct state_message question;
  static struct state_answer answer;
  mach_port_t port = __atomic_load_n(&program_handler.port, __ATOMIC_ACQUIRE);
  if (!port) return KERN_FAILURE;
  question = (struct state_message){.format = message->format,
                                    .type = message->type,
                                    .code_count = message->code_count,
                                    .code = message->code,
                                    .address = message->address,
                                    .flavor = program_handler.flavor,
                                    .count = THREAD_STATE_MAX};
  if (thread_get_state(message->thread.name, question.flavor, question.state, &question.count)) return KERN_FAILURE;
  question.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  question.header.msgh_remote_port = port;
  question.header.msgh_local_port = program_handler.answers;
  question.header.msgh_id = STATE_MESSAGE;
  mach_msg_size_t size =
      (mach_msg_size_t)(offsetof(struct state_message, state) + question.count * sizeof *question.state);
  if (mach_msg(&question.header, MACH_SEND_MSG, size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) ||
      mach_msg(&answer.header, MACH_RCV_MSG, 0, sizeof answer, program_handler.answers, MACH_MSG_TIMEOUT_NONE,
               MACH_PORT_NULL))
    return KERN_FAILURE;
  if (answer.result) return answer.result;
  return thread_set_state(message->thread.name, answer.flavor, answer.state, answer.count);
}
static kern_return_t ask_program(const struct fault_message *message) {
  begin_unknown_call(); // its handler can't wait for us to put a page back, because we wait for the handler
  kern_return_t result = forward(message);
  end_unknown_call();
  return result;
}
static kern_return_t handle(const struct fault_message *message) {
  struct frozen_memory *f = frozen_memory();
  thread_t thread = message->thread.name;
  arm_thread_state64_t state;
  mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
  // Programs that this one has started inherit the port. Those aren't our business.
  if (message->task.name != mach_task_self()) return KERN_FAILURE;
  if (message->code != KERN_PROTECTION_FAILURE && message->code != KERN_INVALID_ADDRESS) return ask_program(message);
  if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count)) return KERN_FAILURE;
  const struct touch touch = {(uint64_t)message->address, (uint64_t)arm_thread_state64_get_pc(state), thread};
  take_lock_urgently(&f->lock);
  int ours = restore_touched(f, &touch);
  release_lock(&f->lock);
  return ours ? KERN_SUCCESS : ask_program(message);
}
static void answer(const struct fault_message *message, kern_return_t result) {
  enum { ANSWER_ID = 100 }; // more than that of the message
  struct fault_answer answer = {.format = message->format, .result = result};
  answer.header.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(message->header.msgh_bits), 0);
  answer.header.msgh_size = sizeof answer;
  answer.header.msgh_remote_port = message->header.msgh_remote_port;
  answer.header.msgh_id = message->header.msgh_id + ANSWER_ID;
  mach_msg(&answer.header, MACH_SEND_MSG, sizeof answer, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}
static void *serve(void *unused) {
  static struct fault_message message;
  pthread_setname_np("minibun faults");
  for (;;) {
    if (mach_msg(&message.header, MACH_RCV_MSG, 0, sizeof message, faults, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL))
      continue;
    answer(&message, handle(&message));
    mach_port_deallocate(mach_task_self(), message.thread.name);
    mach_port_deallocate(mach_task_self(), message.task.name);
  }
  return unused;
}
void catch_touched_pages(void) {
  pthread_t thread = 0;
  pthread_attr_t attributes;
  if (server) return;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &faults) ||
      mach_port_insert_right(mach_task_self(), faults, faults, MACH_MSG_TYPE_MAKE_SEND) ||
      mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &program_handler.answers)) {
    frozen_memory()->hopeless = 1;
    return;
  }
  pthread_attr_init(&attributes);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0); // other threads wait for it
  int failed = pthread_create(&thread, &attributes, serve, 0);
  pthread_attr_destroy(&attributes);
  if (!failed) {
    server = pthread_mach_thread_np(thread);
    server_stack = (uint64_t)thread; // the system keeps that at the top
    failed =
        task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, faults,
                                 (exception_behavior_t)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), THREAD_STATE_NONE);
  }
  if (failed) frozen_memory()->hopeless = 1;
}
