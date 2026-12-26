// Failing must look the same too.
await Bun.sleep(1500);
console.log("about to fail");
process.on("exit", (code) => console.log("exit", code));
const missing = null;
console.log(missing.property);
