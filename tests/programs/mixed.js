// Everything at once, with pauses of random length, so that freezing and waking happen at all kinds of moments.
import { isMainThread, parentPort, Worker } from "node:worker_threads";
const hash = (data) => Bun.hash(data).toString(36);
const makeList = (name) => Array.from({ length: 20000 }, (_, i) => ({ i, s: name + i, n: [i * 3, i / 7] }));
if (isMainThread) {
  const ask = (worker, number) =>
    new Promise((resolve) => {
      worker.once("message", resolve);
      worker.postMessage(number);
    });
  const workers = [0, 1, 2].map(() => new Worker(process.env.PROGRAM));
  const list = makeList("m");
  const listHash = hash(JSON.stringify(list));
  const bytes = new Uint8Array(4e6).map((_, i) => (i * 2654435761) >>> 13);
  const bytesHash = hash(bytes);
  const body = Buffer.from(bytes.subarray(0, 70000));
  const bodyHash = hash(body);
  const server = Bun.serve({ port: 0, fetch: async (request) => new Response(hash(await request.arrayBuffer())) });
  const post = async () => (await fetch(server.url, { method: "POST", body })).text();
  const checks = {
    heap: () => hash(JSON.stringify(list)) === listHash,
    bytes: () => hash(bytes) === bytesHash,
    workers: async (round) => (await Promise.all(workers.map((w, i) => ask(w, round * 31 + i)))).every(Boolean),
    http: async () => (await Promise.all([post(), post(), post(), post()])).every((text) => text === bodyHash),
    process: async () => {
      const child = Bun.spawn(["cat"], { stdin: "pipe", stdout: "pipe" });
      child.stdin.write(body);
      child.stdin.end();
      return hash(await new Response(child.stdout).arrayBuffer()) === bodyHash;
    },
    fresh: (round) => {
      const buffer = Buffer.alloc(3e6);
      const clean = buffer.every((byte) => byte === 0);
      buffer.fill(round);
      if (round % 3 === 0) Bun.gc(false);
      return clean;
    },
  };
  const wrong = [];
  const names = Object.keys(checks);
  const end = Date.now() + 12000;
  for (let round = 0; Date.now() < end; round++) {
    await Bun.sleep(Math.random() * (round % 10 ? 120 : 900));
    const name = names[Math.floor(Math.random() * names.length)];
    if (!(await checks[name](round))) wrong.push(name);
  }
  console.log("wrong:", wrong.join() || "nothing");
  process.exit(0);
} else {
  const list = makeList("w");
  const expected = hash(JSON.stringify(list));
  parentPort.on("message", (number) => {
    list[number % list.length].i = number % list.length;
    parentPort.postMessage(hash(JSON.stringify(list)) === expected);
  });
}
