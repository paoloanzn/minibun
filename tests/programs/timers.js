// Timers must not fire early, get lost or change order when the program is frozen in between.
const events = [];
const start = performance.now();
let early = 0;
const at = (ms, name) =>
  setTimeout(() => {
    if (performance.now() - start < ms - 2) early++;
    events.push(name);
  }, ms);
for (const [ms, name] of [[3100, "d"], [10, "a"], [1600, "c"], [700, "b"]]) at(ms, name);
let ticks = 0;
const interval = setInterval(() => ticks++, 250);
await Bun.sleep(3400);
clearInterval(interval);
console.log(events.join(""), "early:", early, "ticks:", ticks >= 11 && ticks <= 14);
const slept = performance.now();
await Bun.sleep(2000);
console.log("slept", performance.now() - slept >= 1998);
