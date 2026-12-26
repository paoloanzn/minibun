// Signals from outside and inside, that arrive while the program is idle.
let count = 0;
process.on("SIGUSR2", () => count++);
process.on("SIGHUP", () => console.log("hangup"));
for (let i = 0; i < 3; i++) {
  await Bun.sleep(1200);
  process.kill(process.pid, "SIGUSR2");
  await Bun.spawn(["sh", "-c", `kill -HUP ${process.pid}`]).exited;
  await Bun.sleep(100);
  console.log("received", count);
}
process.on("SIGTERM", () => {
  console.log("terminated");
  process.exit(3);
});
setTimeout(() => Bun.spawn(["sh", "-c", `kill -TERM ${process.pid}`]), 900);
await Bun.sleep(20000);
