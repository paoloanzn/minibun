// Streams, compression, encryption and text, on several native threads.
import { createCipheriv, createHash, pbkdf2 } from "node:crypto";
import { pipeline } from "node:stream/promises";
import { Readable, Writable } from "node:stream";
import { createGunzip, createGzip } from "node:zlib";
const hash = (data) => createHash("sha256").update(data).digest("hex").slice(0, 16);
const input = Buffer.from(Array.from({ length: 1.5e6 }, (_, i) => (i * i) % 253));
for (let round = 0; round < 3; round++) {
  const parts = [];
  const sink = new Writable({ write: (chunk, _, done) => (parts.push(Buffer.from(chunk)), done()) });
  await pipeline(Readable.from([input, input.subarray(round)]), createGzip(), createGunzip(), sink);
  console.log(hash(Buffer.concat(parts)), hash(Bun.gunzipSync(Bun.gzipSync(input))));
  const cipher = createCipheriv("aes-256-cbc", Buffer.alloc(32, round), Buffer.alloc(16, 1));
  console.log(hash(Buffer.concat([cipher.update(input), cipher.final()])));
  const keys = [1, 2, 3, 4].map((i) => new Promise((done) => pbkdf2("p" + i, "s", 20000, 32, "sha512", (_, k) => done(k))));
  console.log(hash(Buffer.concat(await Promise.all(keys))));
  console.log(new TextDecoder().decode(new TextEncoder().encode("žluťoučký kůň 🐎".normalize("NFD"))).length);
  await Bun.sleep(1200);
}
