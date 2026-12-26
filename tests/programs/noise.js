// Memory that can't be compressed. All of it must come back exactly.
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex");
const noise = new Uint8Array(12e6);
let x = 123456789;
for (let i = 0; i < noise.length; i++) {
  x ^= x << 13;
  x ^= x >>> 17;
  x ^= x << 5;
  noise[i] = x;
}
const before = hash(noise);
for (let i = 0; i < 3; i++) {
  await Bun.sleep(1200);
  console.log(i, hash(noise) === before);
}
console.log(before);
