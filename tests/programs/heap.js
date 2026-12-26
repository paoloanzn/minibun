// Many small objects, garbage collection in between, and everything must survive long pauses.
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
const map = new Map();
for (let round = 0; round < 4; round++) {
  for (let i = 0; i < 60000; i++) map.set("k" + i, { v: i * round, a: [i, i + 1], t: "x".repeat(i % 50) });
  console.log("round", round, hash(JSON.stringify([...map])));
  Bun.gc(true);
  await Bun.sleep(round * 700);
}
map.set("k7", "changed");
await Bun.sleep(1500);
console.log("changed", hash(JSON.stringify([...map])));
