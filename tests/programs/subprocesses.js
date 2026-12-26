// Children start as copies of this process, before and after it has been idle.
import { execSync, spawn } from "node:child_process";
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
const big = Buffer.alloc(3e6, "some data ");
for (let round = 0; round < 3; round++) {
  const outputs = await Promise.all(
    Array.from({ length: 20 }, async (_, i) => {
      const child = Bun.spawn(["sh", "-c", `echo child ${i}; cat`], { stdin: "pipe", stdout: "pipe" });
      child.stdin.write("data" + i);
      child.stdin.end();
      return new Response(child.stdout).text();
    }),
  );
  console.log(hash(outputs.join()), execSync("echo sync").toString().trim());
  const cat = Bun.spawn(["cat"], { stdin: "pipe", stdout: "pipe" });
  cat.stdin.write(big);
  cat.stdin.end();
  console.log(hash(new Uint8Array(await new Response(cat.stdout).arrayBuffer())));
  const code = await new Promise((resolve) => spawn("sh", ["-c", "sleep 1.2; exit 7"]).on("exit", resolve));
  console.log("exit", code);
}
process.exit(0); // Bun 1.1 and 1.2 would wait forever
