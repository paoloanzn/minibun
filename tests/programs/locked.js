// Memory that isn't executable can't become so any more, not even if it was before (PR_SET_MDWE). Claude Code does this.
import { dlopen } from "bun:ffi";
const { symbols } = dlopen("libc.so.6", { prctl: { args: ["i32", "u64", "u64", "u64", "u64"], returns: "i32" } });
const compute = (n) => {
  let sum = 0;
  for (let i = 0; i < n; i++) sum = (sum * 31 + (i ^ (sum >> 3))) | 0;
  return sum;
};
console.log(compute(3e6));
console.log("locked", symbols.prctl(65, 3n, 0n, 0n, 0n));
for (let i = 0; i < 3; i++) {
  await Bun.sleep(900);
  console.log(compute(3e6), new RegExp(`(a|b${i})+c`).test("aab" + i + "c"), symbols.prctl(66, 0n, 0n, 0n, 0n));
}
process.exit(0);
