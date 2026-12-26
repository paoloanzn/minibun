// WebAssembly memory. Bun finds out about reads that are out of bounds through SIGSEGV, which minibun uses too.
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
// (func (export "f") (param i32) (result i32) local.get 0 i32.load)
const code = [
  0, 97, 115, 109, 1, 0, 0, 0, 1, 6, 1, 96, 1, 127, 1, 127, 3, 2, 1, 0, 5, 3, 1, 0, 1, 7, 5, 1, 1, 102, 0, 0, 10, 9, 1,
  7, 0, 32, 0, 40, 2, 0, 11,
];
const { f } = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(code))).exports;
const trap = () => {
  try {
    return f(0x7ffffff0);
  } catch (error) {
    return error.constructor.name;
  }
};
const memory = new WebAssembly.Memory({ initial: 16, maximum: 1000 });
new Uint8Array(memory.buffer).fill(7);
for (let i = 0; i < 3; i++) {
  console.log(trap(), f(4), hash(new Uint8Array(memory.buffer)));
  await Bun.sleep(1200);
  console.log(trap(), f(4), hash(new Uint8Array(memory.buffer)));
  memory.grow(50);
}
