// Large buffers, fresh ones that must be zero, and kept ones that must keep their data.
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
const big = new Uint8Array(150e6);
for (let i = 0; i < big.length; i += 4096) big[i] = i;
await Bun.sleep(50);
console.log("large", hash(big));
let dirty = 0;
const kept = [];
for (let i = 0; i < 300; i++) {
  const b = Buffer.alloc(200000);
  for (let j = 0; j < b.length; j += 997) dirty |= b[j];
  b.fill(i);
  if (i % 7 === 0) kept.push(b);
  if (i % 50 === 0) {
    Bun.gc(true);
    await Bun.sleep(120);
  }
}
console.log("fresh", dirty);
for (let i = 0; i < 2; i++) {
  await Bun.sleep(1500);
  console.log("kept", hash(Buffer.concat(kept)), hash(big));
}
