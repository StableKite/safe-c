// Gate: the compiler builtins checked code can call are the checked-in lists, and none crashes the compiler.
//
// Every builtin in Builtins.td is called with each common argument form under -fsafe-c and -fsafe-cxx,
// compiled all the way to an object file for two targets. A call "compiles" when it gives no error on its
// own: later checks are skipped once a file has any error, so each candidate is compiled again alone.
// A builtin the compiler gains with an upstream merge shows up here as a difference in accepted-*.txt,
// and a builtin that crashes ClangIR or the code generator fails the gate.
//
//   bun clang/utils/safe-c/builtins/check.ts [--clang PATH] [--update]
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from "fs";
import { tmpdir } from "os";
import { join, dirname } from "path";

const here = dirname(new URL(import.meta.url).pathname);
const root = join(here, "../../../..");
const arg = (n: string) => { const i = process.argv.indexOf(n); return i < 0 ? undefined : process.argv[i + 1]; };
const clang = arg("--clang") ?? join(root, "build.noindex/bin/clang");

const td = readFileSync(join(root, "clang/include/clang/Basic/Builtins.td"), "utf8");
const names = [...new Set([...td.matchAll(/Spellings = \[([^\]]*)\]/g)].flatMap((m) => [...m[1].matchAll(/"([A-Za-z_0-9]+)"/g)].map((x) => x[1])))].sort();
const forms = ["()", "(n)", "(p)", "(p, n)", "(p, p, n)", "(p, q)", "(n, n)", "(n, n, &m)", "(d)", "(d, d)", "(p, n, n)", "(s)", "(s, s)", "(s, n)", "(&m, n)", "(&m, n, n)"];
const triples = ["arm64-apple-macos14", "x86_64-linux-gnu"];
const langs = { c: ["-x", "c", "-std=c23", "-fsafe-c"], cxx: ["-x", "c++", "-std=c++20", "-fsafe-cxx", "-nostdinc++"] };
const line = (name: string, form: string, i: number) => `void t${i}(int *p, int *q, int n, double d, const char *s) { int m = 0; (void)${name}${form}; (void)m; }`;

const dir = mkdtempSync(join(tmpdir(), "builtins-"));
let compiles = 0, serial = 0;
const crashes: string[] = [];
async function compile(lang: keyof typeof langs, triple: string, text: string, what: string) {
  const file = join(dir, `f${serial++}.${lang === "c" ? "c" : "cpp"}`);
  writeFileSync(file, text);
  const p = Bun.spawn([clang, "-target", triple, ...langs[lang], "-c", "-o", "/dev/null", "-ferror-limit=0", "-fno-caret-diagnostics", "-fno-crash-diagnostics", file], { stderr: "pipe", stdout: "ignore" });
  const err = await new Response(p.stderr).text();
  const code = await p.exited;
  compiles++;
  if (code !== 0 && code !== 1) crashes.push(`${what} (${lang}, ${triple}): exit ${code} ${err.split("\n").find((l) => /Assertion|UNREACHABLE|error:/.test(l)) ?? ""}`);
  return { code, err };
}
async function pool<T>(items: T[], fn: (t: T) => Promise<void>) {
  const q = [...items];
  await Promise.all(Array.from({ length: 8 }, async () => { for (let x; (x = q.pop()) !== undefined; ) await fn(x); }));
}

let bad = false;
for (const lang of Object.keys(langs) as (keyof typeof langs)[]) {
  // Pass 1: all forms of one builtin in one file; a line with no error is a candidate.
  const cands = new Set<string>();
  await pool(names.flatMap((n) => triples.map((t) => [n, t] as const)), async ([name, triple]) => {
    const { err } = await compile(lang, triple, forms.map((f, i) => line(name, f, i)).join("\n") + "\n", name);
    const refused = new Set<number>();
    for (const m of err.matchAll(/:(\d+):\d+: (?:fatal error|error)/g)) refused.add(+m[1]);
    forms.forEach((f, i) => { if (!refused.has(i + 1)) cands.add(`${name} ${f}`); });
  });
  // Pass 2: each candidate alone, for every target; it compiles if any target takes it.
  const ok = new Map<string, Set<string>>();
  await pool([...cands].flatMap((c) => triples.map((t) => [c, t] as const)), async ([c, triple]) => {
    const [name, ...f] = c.split(" ");
    const form = f.join(" ");
    const { code } = await compile(lang, triple, line(name, form, 0) + "\n", `${name}${form}`);
    if (code === 0) (ok.get(name) ?? ok.set(name, new Set()).get(name)!).add(form);
  });
  const got = [...ok.keys()].sort().map((k) => `${k} ${forms.filter((f) => ok.get(k)!.has(f)).join(" ")}`);
  const listFile = join(here, `accepted-${lang}.txt`);
  if (process.argv.includes("--update")) { writeFileSync(listFile, got.join("\n") + "\n"); console.log(`builtins: wrote ${got.length} to accepted-${lang}.txt`); continue; }
  const want = readFileSync(listFile, "utf8").split("\n").filter(Boolean);
  const extra = got.filter((l) => !want.includes(l)), gone = want.filter((l) => !got.includes(l));
  if (extra.length) console.error(`builtins (${lang}): compiles, and not in accepted-${lang}.txt:\n  ${extra.join("\n  ")}\n  Decide whether checked code may call it (a rule or a refusal in SemaSafeC.cpp), then --update.`);
  if (gone.length) console.error(`builtins (${lang}): in accepted-${lang}.txt, and no longer compiles:\n  ${gone.join("\n  ")}\n  If that is intended, --update.`);
  bad ||= extra.length > 0 || gone.length > 0;
  // The gate must be able to fail: known answers, and counts that cannot be zero.
  const has = (n: string) => ok.has(n);
  if (names.length < 800 || (lang === "c" && (!has("__builtin_popcount") || has("__builtin_unreachable") || has("__builtin_alloca")))) { console.error(`builtins (${lang}): the census itself is broken (${names.length} builtins, ${ok.size} compile)`); bad = true; }
  console.log(`builtins (${lang}): ${names.length} builtins, ${ok.size} compile, ${bad ? "DIFFERENT from" : "same as"} accepted-${lang}.txt`);
}
rmSync(dir, { recursive: true });
if (crashes.length) { console.error(`builtins: the compiler crashed on ${crashes.length}:\n  ${crashes.slice(0, 20).join("\n  ")}`); process.exit(1); }
console.log(`builtins: ${compiles} compiles, 0 crashes`);
process.exit(bad ? 1 : 0);
