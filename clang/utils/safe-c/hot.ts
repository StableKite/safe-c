// Checks many small programs with safe-c-hot (clang/tools/safe-c-hot), which reads each list of headers once instead of
// once per program. A program is `undefined` in the result when it wasn't checked this way; check those one at a time.
// That is all of them with COLD=1, or when safe-c-hot isn't built from the current source.
//
//   bun clang/utils/safe-c/hot.ts    the corpus both ways: every message, position and exit status must match
import { existsSync, mkdtempSync, readFileSync, readdirSync, realpathSync, rmSync, writeFileSync } from "fs";
import { dirname, join } from "path";
import { cpus, tmpdir } from "os";

export type Result = { code: number; err: string };

// The tool beside this compiler, if Ninja says both match the source. A stale one would test yesterday's compiler.
function tool(cc: string): string | undefined {
  if (process.env.COLD) return;
  try {
    const bin = dirname(cc), exe = join(bin, "safe-c-hot");
    if (realpathSync(cc) !== realpathSync(join(bin, "clang"))) return;
    const n = Bun.spawnSync(["ninja", "-C", join(bin, ".."), "-n", "-d", "explain", "clang", "safe-c-hot"]);
    // Why Ninja would build something. A new commit is no reason: it only changes the revision in the version text.
    const why = (n.stdout.toString() + n.stderr.toString()).split("\n").filter((l) => l.startsWith("ninja explain:"))
      .filter((l) => !l.endsWith(" is dirty") && !/ (\S*\/)?(VCSRevision\.h|VCSVersion\.inc) older than /.test(l));
    if (existsSync(exe) && n.exitCode === 0 && why.length === 0) return exe;
  } catch {}
  console.log("checking one program at a time; faster after: ninja -C build.noindex clang safe-c-hot");
}

// The #include <...> lines a program starts with, and what follows them. Comments between them are dropped.
export function split(src: string) {
  const lines = src.split("\n"), includes: string[] = [];
  let end = 0, comment = false;
  for (let i = 0; i < lines.length; i++) {
    const l = lines[i].trim();
    if (!comment && /^#\s*include\s*<[^>]+>\s*(\/\/.*[^\\])?$/.test(l)) {
      includes.push(l.replace(/^#\s*include\s*(<[^>]+>).*$/, "#include $1\n"));
      end = i + 1;
    } else if (comment || l.startsWith("/*")) {
      comment = !l.includes("*/");
      if (!comment && !l.endsWith("*/")) break;
    } else if (l !== "" && !(l.startsWith("//") && !l.endsWith("\\"))) break;
  }
  return { includes: includes.join(""), rest: lines.slice(end).join("\n"), moved: end - includes.length };
}

export async function hot(cc: string, flags: string[], programs: string[]): Promise<(Result | undefined)[]> {
  const out: (Result | undefined)[] = Array(programs.length).fill(undefined);
  const exe = tool(cc);
  if (!exe) return out;
  const dir = mkdtempSync(join(tmpdir(), "hot-"));
  try {
    const empty = join(dir, "x.c");
    writeFileSync(empty, "");
    const cc1 = Bun.spawnSync([cc, ...flags, "-###", empty]).stderr.toString().split("\n").find((l) => l.includes('"-cc1"'));
    if (!cc1) return out;
    const args = [...cc1.matchAll(/"((?:[^"\\]|\\.)*)"/g)].map((m) => m[1].replace(/\\(.)/g, "$1")).slice(2);
    const groups = new Map<string, number[]>(), moved: number[] = [];
    programs.forEach((src, i) => {
      const p = split(src);
      moved[i] = p.moved;
      writeFileSync(join(dir, `${i}.in`), p.rest);
      groups.set(p.includes, [...(groups.get(p.includes) ?? []), i]);
    });
    // Big groups are cut up so that every core has work.
    const jobs = [...groups].flatMap(([includes, all]) =>
      Array.from({ length: Math.ceil(all.length / 150) }, (_, k) => ({ includes, ids: all.slice(k * 150, (k + 1) * 150) })));
    let next = 0;
    await Promise.all(Array.from({ length: cpus().length }, async () => {
      while (next < jobs.length) {
        const n = next++, { includes, ids } = jobs[n], main = join(dir, `includes${n}.c`);
        writeFileSync(main, includes);
        const p = Bun.spawn([exe, main, "--", ...args], {
          stdin: new Blob([ids.map((i) => `${join(dir, `${i}.in`)}\t${join(dir, `${i}.out`)}\n`).join("")]),
          stdout: "pipe", stderr: "ignore",
        });
        const codes = (await new Response(p.stdout).text()).split("\n").filter(Boolean).map(Number);
        await p.exited;
        codes.forEach((code, k) => {
          // Only a plain yes or no counts: a crash is checked again on its own.
          if (code > 1) return;
          const i = ids[k];
          const err = readFileSync(join(dir, `${i}.out`), "utf8")
            .replaceAll(main, "program").replace(/^program:(\d+):/gm, (_, l) => `program:${+l + moved[i]}:`);
          out[i] = { code, err };
        });
      }
    }));
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
  return out;
}

// Both ways over the corpus: the exit status and every message must be the same.
if (import.meta.main) {
  const root = join(import.meta.dir, "../../.."), corpus = join(import.meta.dir, "corpus");
  const cc = process.env.SAFEC || join(root, "build.noindex/bin/clang");
  const sys = process.platform === "darwin" ? ["-isysroot", Bun.spawnSync(["xcrun", "--show-sdk-path"]).stdout.toString().trim()] : [];
  const flags = ["-fsafe-c", "-w", ...sys, "-I", join(root, "safe-c-std"), "-fsyntax-only"];
  const all = readdirSync(corpus).filter((f) => f.endsWith(".txt"))
    .flatMap((f) => readFileSync(join(corpus, f), "utf8").split(/^\/\/\/\/ /m).slice(1)).map((p) => p.slice(p.indexOf("\n") + 1));
  const fast = await hot(cc, flags, all), dir = mkdtempSync(join(tmpdir(), "cold-"));
  // An error at the end of the file has a line number past the end: the buffer goes on after the program.
  const text = (s: string, src: string) => s.split("\n").filter((l) => /: (fatal error|error|warning|note): /.test(l))
    .map((l) => l.replace(/^program:(\d+):\d+:/, (m, n) => (+n >= src.trimEnd().split("\n").length ? "program:end:" : m))).join("\n");
  let next = 0, used = 0, differ = 0;
  await Promise.all(Array.from({ length: cpus().length }, async () => {
    while (next < all.length) {
      const i = next++, h = fast[i], f = join(dir, `${i}.c`);
      if (!h) continue;
      used++;
      writeFileSync(f, all[i]);
      const p = Bun.spawn([cc, ...flags, f], { stdout: "ignore", stderr: "pipe" });
      const err = (await new Response(p.stderr).text()).replaceAll(f, "program");
      const a = text(err, all[i]), b = text(h.err, all[i]);
      if ((await p.exited) === h.code && a === b) continue;
      if (++differ <= 10) console.log(`DIFFERS\n${all[i]}\n--- one at a time: ${p.exitCode}\n${a}\n--- hot: ${h.code}\n${b}`);
    }
  }));
  rmSync(dir, { recursive: true, force: true });
  console.log(`hot: ${all.length} programs, ${used} checked both ways, ${differ} differ`);
  // Nearly all must have been compared, or this would pass by comparing nothing.
  process.exit(differ || used < all.length * 0.95 ? 1 : 0);
}
