// Machine code that is generated, optimized, thrown away and used again after pauses.
const fib = (n) => (n < 2 ? n : fib(n - 1) + fib(n - 2));
const shapes = [(i) => ({ a: i }), (i) => ({ b: 1, a: i }), (i) => ({ c: 1, d: 2, a: i * 2 })];
const sum = (n) => {
  let total = 0;
  for (let i = 0; i < n; i++) total += shapes[i % shapes.length](i).a;
  return total;
};
for (let round = 0; round < 4; round++) {
  console.log(fib(25 + round), sum(300000), new Function("x", `return x * ${round} + 1`)(20));
  const pattern = new RegExp(`(\\d+)-(\\w{${round + 1}})`, "g");
  console.log([..."12-abcd 3-efghij 456-klmnop".matchAll(pattern)].map((m) => m.slice(1).join()).join(" "));
  shapes.push((i) => ({ ["e" + round]: 0, a: -i }));
  await Bun.sleep(1100);
}
