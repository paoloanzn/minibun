// Files, large and small, read and written right after having been idle.
import { appendFileSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { readFile, writeFile } from "node:fs/promises";
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
const directory = mkdtempSync("files-");
const data = Buffer.from(Array.from({ length: 2e6 }, (_, i) => (i * 31) % 251));
for (let i = 0; i < 3; i++) {
  writeFileSync(`${directory}/sync${i}`, data.subarray(i * 1000));
  await writeFile(`${directory}/async${i}`, data.subarray(i * 5000));
  await Bun.write(`${directory}/bun${i}`, data.subarray(i * 9000));
  appendFileSync(`${directory}/log`, `line ${i}\n`);
  await Bun.sleep(1200);
  console.log(hash(readFileSync(`${directory}/sync${i}`)), hash(await readFile(`${directory}/async${i}`)));
  console.log(hash(await Bun.file(`${directory}/bun${i}`).arrayBuffer()), statSync(`${directory}/log`).size);
}
console.log(readdirSync(directory).sort().join(), readFileSync(`${directory}/log`, "utf8"));
rmSync(directory, { recursive: true });
