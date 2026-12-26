// Several JS threads, that wait, wake each other up, come and go.
import { isMainThread, parentPort, Worker } from "node:worker_threads";
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
if (isMainThread) {
  const start = () => new Worker(process.env.PROGRAM);
  const ask = (worker) =>
    new Promise((resolve) => {
      worker.once("message", resolve);
      worker.once("error", (error) => resolve("error: " + error.message));
      worker.postMessage("go");
    });
  const workers = [start(), start(), start()];
  for (let i = 0; i < 3; i++) {
    console.log((await Promise.all(workers.map(ask))).join());
    await Bun.sleep(1500);
  }
  await workers.pop().terminate();
  await Bun.sleep(800);
  workers.push(start());
  console.log((await Promise.all(workers.map(ask))).join());
  // Two threads sleeping on shared memory
  const shared = new Int32Array(new SharedArrayBuffer(8));
  setTimeout(() => Atomics.store(shared, 0, 1), 900);
  while (Atomics.load(shared, 0) === 0) await Bun.sleep(100);
  console.log("shared", shared[0]);
  process.exit(0);
} else {
  const list = Array.from({ length: 20000 }, (_, i) => ({ i, s: "w" + i }));
  parentPort.on("message", () => parentPort.postMessage(hash(JSON.stringify(list))));
}
