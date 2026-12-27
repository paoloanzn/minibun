// Runs one test. CMakeLists.txt lists them all.
//   runner compressor                             packs and unpacks all kinds of pages, of the size it is built for
//   runner patcher <minibun> <bun>               what it accepts and refuses, and how the result can be turned off
//   runner program <minibun> <bun> <program.js>  a program must behave the same when patched
//   runner memory <minibun> <bun>                an idle server must use 10 times less memory, and still answer
#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <random>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#endif

extern "C" {
// From src/compression/page_codec.h
void prepare_packer(void *memory);
std::uint32_t pack_page(void *memory, const unsigned char *page, unsigned char *out);
void prepare_unpacking();
void unpack_page(const unsigned char *in, std::uint32_t size, unsigned char *page);
}

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr double kMinRatio = 10;

void check(bool condition, const std::string &what) {
  if (!condition) throw std::runtime_error(what);
}
std::string read_file(const fs::path &path) {
  const std::ifstream in(path, std::ios::binary);
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}
void write_file(const fs::path &path, std::string_view content) { std::ofstream(path, std::ios::binary) << content; }

/** A directory next to the build, where everything a test writes goes. */
class TemporaryDirectory {
public:
  TemporaryDirectory() {
    std::string name = (fs::current_path() / "test-XXXXXX").string();
    check(mkdtemp(name.data()) != nullptr, "can't make a directory");
    path_ = name;
  }
  ~TemporaryDirectory() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }
  TemporaryDirectory(const TemporaryDirectory &) = delete;
  TemporaryDirectory(TemporaryDirectory &&) = delete;
  TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
  TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;
  [[nodiscard]] fs::path operator/(std::string_view name) const { return path_ / name; }

private:
  fs::path path_;
};

/** A program that is running, with its output going to files. */
class Process {
public:
  Process(std::vector<std::string> command, std::vector<std::string> environment, fs::path output)
      : output_(std::move(output)) {
    for (const std::string name : {"PATH", "HOME"}) {
      const char *value = std::getenv(name.c_str()); // NOLINT(concurrency-mt-unsafe): there is one thread
      if (value != nullptr) environment.push_back(name + "=" + value);
    }
    posix_spawn_file_actions_t files{};
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&files, 1, (output_.string() + ".out").c_str(), kCreate, kMode);
    posix_spawn_file_actions_addopen(&files, 2, (output_.string() + ".err").c_str(), kCreate, kMode);
    posix_spawn_file_actions_addchdir_np(&files, output_.parent_path().c_str());
    const int error =
        posix_spawnp(&id_, command[0].c_str(), &files, nullptr, pointers(command).data(), pointers(environment).data());
    posix_spawn_file_actions_destroy(&files);
    check(error == 0, "can't run " + command[0]);
  }
  ~Process() {
    if (id_ == 0) return;
    kill(id_, SIGKILL);
    waitpid(id_, nullptr, 0);
  }
  Process(const Process &) = delete;
  Process(Process &&) = delete;
  Process &operator=(const Process &) = delete;
  Process &operator=(Process &&) = delete;

  /** Returns the exit code, or minus the signal that ended it. */
  int wait(std::chrono::seconds limit) {
    const auto deadline = Clock::now() + limit;
    int status = 0;
    while (waitpid(id_, &status, WNOHANG) == 0) {
      check(Clock::now() < deadline, output_.filename().string() + " takes too long. Its output so far:\n" +
                                         standard_output() + standard_error());
      std::this_thread::sleep_for(5ms);
    }
    id_ = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
  }
  [[nodiscard]] std::string standard_output() const { return read_file(output_.string() + ".out"); }
  [[nodiscard]] std::string standard_error() const { return read_file(output_.string() + ".err"); }
#ifdef __APPLE__
  [[nodiscard]] double resident_megabytes() const { return static_cast<double>(usage().ri_resident_size) / kMegabyte; }
  /** What Activity Monitor shows: without what can be read from a file again. */
  [[nodiscard]] double footprint_megabytes() const {
    return static_cast<double>(usage().ri_phys_footprint) / kMegabyte;
  }
  [[nodiscard]] double processor_seconds() const {
    mach_timebase_info_data_t tick;
    mach_timebase_info(&tick);
    const rusage_info_v4 used = usage();
    constexpr double kNanoseconds = 1e9;
    return static_cast<double>(used.ri_user_time + used.ri_system_time) * tick.numer / tick.denom / kNanoseconds;
  }
#else
  /** What /proc/<id>/status calls VmRSS is only an estimate. This counts. */
  [[nodiscard]] double resident_megabytes() const {
    std::istringstream words(read_file("/proc/" + std::to_string(id_) + "/smaps_rollup"));
    std::string word;
    while (words >> word && word != "Rss:") {
    }
    double kilobytes = 0;
    check(static_cast<bool>(words >> kilobytes), "it isn't running any more");
    return kilobytes / 1024;
  }
  [[nodiscard]] double processor_seconds() const {
    const std::string stat = read_file("/proc/" + std::to_string(id_) + "/stat");
    std::istringstream words(stat.substr(stat.rfind(')') + 1)); // the name comes first, and may contain anything
    std::string word;
    constexpr int kWordsBefore = 11;
    for (int i = 0; i < kWordsBefore; i++) words >> word;
    double user = 0;
    double system = 0;
    check(static_cast<bool>(words >> user >> system), "it isn't running any more");
    return (user + system) / static_cast<double>(sysconf(_SC_CLK_TCK));
  }
#endif

private:
#ifdef __APPLE__
  static constexpr double kMegabyte = 1024 * 1024;
  [[nodiscard]] rusage_info_v4 usage() const {
    rusage_info_v4 info{};
    check(proc_pid_rusage(id_, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&info)) == 0,
          "it isn't running any more");
    return info;
  }
#endif
  static constexpr int kCreate = O_WRONLY | O_CREAT | O_TRUNC;
  static constexpr mode_t kMode = 0600;
  static std::vector<char *> pointers(std::vector<std::string> &strings) {
    std::vector<char *> result;
    result.reserve(strings.size() + 1);
    for (std::string &string : strings) result.push_back(string.data());
    result.push_back(nullptr);
    return result;
  }
  fs::path output_;
  pid_t id_ = 0;
};

struct Result {
  int code;
  std::string output, errors;
};
Result run(const std::vector<std::string> &command, const fs::path &output,
           const std::vector<std::string> &variables = {}) {
  Process process(command, variables, output);
  const int code = process.wait(100s);
  return {.code = code, .output = process.standard_output(), .errors = process.standard_error()};
}

struct Tools {
  std::string patcher, bun;
};
void compile(const Tools &tools, const fs::path &source, const fs::path &program) {
  const Result result =
      run({tools.bun, "build", "--compile", source, "--outfile", program}, program.string() + "-build");
  check(result.code == 0, "bun build failed: " + result.output + result.errors);
}
void patch(const Tools &tools, const fs::path &program, const fs::path &patched) {
  const Result result = run({tools.patcher, program, patched}, patched.string() + "-patch");
  check(result.code == 0, "minibun failed: " + result.errors);
}

// ---------------------------------------------------------------- the compressor

constexpr std::size_t kPage = PAGE;
constexpr std::size_t kPackerSize = 5 * kPage;
constexpr std::size_t kMargin = 8;         // both directions may go this far past the end
constexpr unsigned char kUntouched = 0xa5; // what is there

using Page = std::vector<unsigned char>;

void check_round_trip(const Page &page) {
  static std::vector<std::uint64_t> packer;
  if (packer.empty()) {
    packer.resize(kPackerSize / sizeof(std::uint64_t));
    prepare_packer(packer.data());
    prepare_unpacking();
  }
  std::vector<unsigned char> packed(2 * kPage + kMargin);
  Page unpacked(kPage + 2 * kMargin, kUntouched);
  const std::uint32_t size = pack_page(packer.data(), page.data(), packed.data());
  check(size > 0 && size <= kPage, "wrong size");
  // Whatever comes next in memory must not matter.
  std::fill(packed.begin() + size, packed.end(), kUntouched);
  unpack_page(packed.data(), size, unpacked.data());
  check(std::equal(page.begin(), page.end(), unpacked.begin()), "a page came back different");
  check(std::all_of(unpacked.end() - kMargin, unpacked.end(), [](unsigned char c) { return c == kUntouched; }),
        "it wrote past the end");
}
std::size_t below(std::mt19937 &random, std::size_t limit) {
  return std::uniform_int_distribution<std::size_t>(0, limit - 1)(random);
}
/** Fills a part of a page with noise, a repeated byte, pointers, small numbers, text, or a copy of what comes before.
 */
void fill(Page &page, std::size_t start, std::size_t end, std::size_t kind, std::mt19937 &random) {
  const std::size_t distance = start == 0 ? 0 : 1 + below(random, start);
  const std::uint64_t base = below(random, SIZE_MAX) & 0xffffffff0000U;
  const std::size_t constant = below(random, 256);
  for (std::size_t at = start; at < end; at++) {
    const std::size_t noise = below(random, 256);
    const std::array<std::size_t, 6> choices{distance == 0 ? 0 : std::size_t{page[at - distance]},
                                             constant,
                                             noise,
                                             (base + at / 8 * 48) >> (at % 8 * 8),
                                             at % 4 == 0 ? noise % 16 : 0,
                                             'a' + noise % 26};
    page[at] = static_cast<unsigned char>(choices.at(kind));
  }
}
Page random_page(std::mt19937 &random) {
  Page page(kPage);
  const std::size_t kinds = 1 + below(random, 6);
  for (std::size_t at = 0; at < kPage;) {
    const std::size_t longest = std::size_t{1} << (1 + below(random, 14));
    const std::size_t end = std::min(kPage, at + 1 + below(random, longest));
    fill(page, at, end, below(random, kinds), random);
    at = end;
  }
  return page;
}
void test_compressor() {
  constexpr int kRounds = 40000;
  std::mt19937 random(1); // NOLINT(cert-msc32-c,cert-msc51-cpp): the same pages every time
  for (int i = 0; i < 256; i++) check_round_trip(Page(kPage, static_cast<unsigned char>(i)));
  for (int i = 0; i < kRounds; i++) check_round_trip(random_page(random));
  std::cout << kRounds << " random pages came back the same\n";
}

// ---------------------------------------------------------------- the patcher

void test_patcher(const Tools &tools) {
  const TemporaryDirectory directory;
  const fs::path program = directory / "program";
  const fs::path patched = directory / "patched";
  write_file(directory / "program.js", "console.log(process.argv.slice(2).join('+'), process.env.MINIBUN);");
  compile(tools, directory / "program.js", program);
  patch(tools, program, patched);
  check(run({patched, "a", "b c"}, directory / "run").output == "a+b c undefined\n", "arguments get lost");
  check(run({patched, "a"}, directory / "run", {"MINIBUN=0"}).output == "a 0\n", "turning it off fails");

  const std::string content = read_file(program);
  write_file(directory / "text", "hello");
  write_file(directory / "empty", "");
  write_file(directory / "short", std::string_view(content).substr(0, 1000));
  write_file(directory / "half", std::string_view(content).substr(0, content.size() / 2));
  const auto refuse = [&](const std::vector<std::string> &command, int code) {
    const Result result = run(command, directory / "refuse");
    check(result.code == code && !result.errors.empty() && !fs::exists(directory / "bad"),
          "it accepts " + command.back());
  };
  for (const fs::path &input : {patched, directory / "text", directory / "empty", directory / "short",
                                directory / "half", directory / "missing", fs::path("/bin/sh"), fs::path("/")}) {
    refuse({tools.patcher, input, directory / "bad"}, 1);
  }
  refuse({tools.patcher, program, directory / "missing/bad"}, 1);
  refuse({tools.patcher, program}, 2);

  patch(tools, program, program); // in place
  check(read_file(program) == read_file(patched), "patching in place gives something else");
}

// ---------------------------------------------------------------- whole programs

void test_program(const Tools &tools, const fs::path &source) {
  const TemporaryDirectory directory;
  const fs::path stock = directory / "stock";
  const fs::path patched = directory / "patched";
  fs::copy_file(source, directory / "program.js");
  compile(tools, directory / "program.js", stock);
  patch(tools, stock, patched);
  const std::vector<std::string> variables{"PROGRAM=" + (directory / "program.js").string()};
  Process first({stock}, variables, stock);
  Process second({patched}, variables, patched);
  const int expected_code = first.wait(100s);
  const int code = second.wait(100s);
  const std::string expected = first.standard_output();
  const std::string output = second.standard_output();
  check(!expected.empty(), "the test program prints nothing: " + first.standard_error());
  std::cout << expected;
  check(code == expected_code && output == expected, "different when patched: exit code " + std::to_string(code) +
                                                         " instead of " + std::to_string(expected_code) + "\n" +
                                                         output + second.standard_error());
}

/** Sends an HTTP request and returns all of the answer. */
std::string request(std::uint16_t port) {
  const int connection = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  constexpr std::string_view kRequest = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  std::string answer;
  if (connect(connection, reinterpret_cast<const sockaddr *>(&address), sizeof address) == 0 &&
      write(connection, kRequest.data(), kRequest.size()) > 0) {
    std::array<char, 1024> part{};
    for (ssize_t size = 0; (size = read(connection, part.data(), part.size())) > 0;)
      answer.append(part.data(), static_cast<std::size_t>(size));
  }
  close(connection);
  return answer;
}
void test_memory(const Tools &tools) {
  const TemporaryDirectory directory;
  write_file(directory / "server.js", "const { port } = Bun.serve({ port: 0, fetch: () => new Response('hello') });"
                                      "console.log(port);");
  compile(tools, directory / "server.js", directory / "stock");
  patch(tools, directory / "stock", directory / "patched");
  const Process stock({directory / "stock"}, {}, directory / "stock");
  const Process patched({directory / "patched"}, {}, directory / "patched");
  std::this_thread::sleep_for(5s);
  constexpr int kSamples = 20;
  double before = 0;
  double after = 0;
  for (int i = 0; i < kSamples; i++) {
    before += stock.resident_megabytes() / kSamples;
    after += patched.resident_megabytes() / kSamples;
    std::this_thread::sleep_for(100ms);
  }
  std::cout << "idle: " << before << " MB, patched: " << after << " MB, " << before / after << " times less\n";
#ifdef __APPLE__
  std::cout << "footprint: " << stock.footprint_megabytes() << " MB, patched: " << patched.footprint_megabytes()
            << " MB\n";
#endif
  const double busy = patched.processor_seconds(); // for the first time that this file runs
  std::cout << "processor time: " << stock.processor_seconds() << " s, patched: " << busy << " s\n";
  for (int i = 0; i < 100; i++) {
    const std::string answer = request(static_cast<std::uint16_t>(std::stoi(patched.standard_output())));
    check(answer.ends_with("hello"), "wrong answer: " + answer);
  }
  check(before / after >= kMinRatio, "it uses too much memory");
  constexpr double kMaxSeconds = 2; // of the seven
  check(busy <= kMaxSeconds, "it does too much while it is idle");
}

int run_test(const std::vector<std::string> &arguments) {
  const std::string name = arguments.empty() ? "" : arguments[0];
  if (name == "compressor" && arguments.size() == 1) {
    test_compressor();
    return 0;
  }
  if (arguments.size() < 3) {
    std::cerr << "usage: see the top of tests/runner.cpp\n";
    return 2;
  }
  const Tools tools{.patcher = arguments[1], .bun = arguments[2]};
  if (name == "patcher") test_patcher(tools);
  else if (name == "memory") test_memory(tools);
  else if (name == "program" && arguments.size() == 4) test_program(tools, arguments[3]);
  else return 2;
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  try {
    return run_test({argv + 1, argv + argc});
  } catch (const std::exception &error) {
    std::cerr << "FAILED: " << error.what() << '\n';
    return 1;
  }
}
