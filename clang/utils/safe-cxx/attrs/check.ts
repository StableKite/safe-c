// Gate: the set of attributes Safe C++ accepts is the checked-in list, accepted.txt.
//
// Every GNU-style spelling in Attr.td is tried under -fsafe-cxx on each kind of declaration and with
// each common argument form. A spelling is "accepted" when some form compiles with no error and no
// warning. An attribute the compiler gains (an upstream merge, a new rule) shows up here as a
// difference, so nobody has to remember to think about it: accepting it is a line in accepted.txt
// that a reviewer sees.
//
//   bun clang/utils/safe-cxx/attrs/check.ts [--clang PATH] [--update]
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from "fs";
import { tmpdir } from "os";
import { join, dirname } from "path";

const here = dirname(new URL(import.meta.url).pathname);
const root = join(here, "../../../..");
const arg = (n: string) => { const i = process.argv.indexOf(n); return i < 0 ? undefined : process.argv[i + 1]; };
const clang = arg("--clang") ?? join(root, "build.noindex/bin/clang");
const listFile = join(here, "accepted.txt");

const td = readFileSync(join(root, "clang/include/clang/Basic/Attr.td"), "utf8");
const names = [...new Set([...td.matchAll(/(?:GNU|GCC|Clang)<"([A-Za-z_0-9]+)"/g)].map((m) => m[1]))].sort();

// One line per form; each in its own namespace so one form's error cannot hide another's.
const shapes = [
  (a: string) => `struct S { int x = 0; }; ${a} S *f(S *p, int n);`,
  (a: string) => `${a} int g(int n) { return n; }`,
  (a: string) => `int h(${a} int *p);`,
  (a: string) => `struct ${a} T { int x = 0; };`,
  (a: string) => `int k(int n) { ${a} int v = n; return v; }`,
  (a: string) => `struct U { ${a} int x = 0; };`,
  (a: string) => `typedef int ${a} t;`,
  (a: string) => `int *${a} q(int n);`,
];
const args = ["", "(1)", '("x")', "(1, 2)", "(int)", "(f)"];
const triples = ["arm64-apple-macos14", "x86_64-linux-gnu"];

const dir = mkdtempSync(join(tmpdir(), "attrs-"));
const accepted = new Set<string>();
let forms = 0;
async function one(name: string, triple: string) {
  const lines: string[] = [];
  for (const shape of shapes) for (const a of args) lines.push(`namespace n${lines.length} { ${shape(`__attribute__((${name}${a}))`)} }`);
  forms += lines.length;
  const file = join(dir, `${name}.${triple}.cpp`);
  writeFileSync(file, lines.join("\n") + "\n");
  const p = Bun.spawn([clang, "-cc1", "-triple", triple, "-std=c++20", "-fsafe-cxx", "-fsyntax-only", "-ferror-limit", "0", "-fno-caret-diagnostics", file], { stderr: "pipe", stdout: "ignore" });
  const err = await new Response(p.stderr).text();
  const code = await p.exited;
  // A crash or a message with no line would make every form look accepted.
  if (code > 1 || code < 0) throw new Error(`${name} (${triple}): compiler exited ${code}\n${err.slice(0, 400)}`);
  const bad = new Set<number>();
  for (const m of err.matchAll(/\.cpp:(\d+):\d+: (?:fatal error|error|warning)/g)) bad.add(+m[1]);
  if (/fatal error/.test(err)) throw new Error(`${name} (${triple}): fatal error stops the file\n${err.slice(0, 400)}`);
  if (bad.size < lines.length) accepted.add(name);
}
const queue = names.flatMap((n) => triples.map((t) => [n, t] as const));
await Promise.all(Array.from({ length: 8 }, async () => { for (let j; (j = queue.pop()); ) await one(j[0], j[1]); }));
rmSync(dir, { recursive: true });

// The gate must be able to fail: these two answers are known, and the counts cannot be zero.
const sane = names.length > 300 && forms > 20000 && accepted.has("noinline") && !accepted.has("returns_nonnull") && !accepted.has("address_space");
if (!sane) { console.error(`attrs: the census itself is broken (${names.length} spellings, ${forms} forms, ${accepted.size} accepted)`); process.exit(1); }

const got = [...accepted].sort();
if (process.argv.includes("--update")) { writeFileSync(listFile, got.join("\n") + "\n"); console.log(`attrs: wrote ${got.length} to accepted.txt`); process.exit(0); }
const want = readFileSync(listFile, "utf8").split("\n").filter(Boolean);
const extra = got.filter((n) => !want.includes(n)), gone = want.filter((n) => !got.includes(n));
if (extra.length || gone.length) {
  if (extra.length) console.error(`attrs: accepted, and not in accepted.txt: ${extra.join(" ")}\n  Each needs a rule (or a refusal) in ProcessDeclAttribute or refuseSafeCXXTypeAttrWithoutRule; then --update.`);
  if (gone.length) console.error(`attrs: in accepted.txt, and now refused: ${gone.join(" ")}\n  If that is intended, --update.`);
  process.exit(1);
}
console.log(`attrs: ${names.length} spellings, ${forms} forms checked, ${got.length} accepted, same as accepted.txt`);
