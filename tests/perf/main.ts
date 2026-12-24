import { spawn, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { availableParallelism } from "node:os";
import { basename, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const perfDir = join(root, "tests/perf");
const buildDir = "build/perf";
const guestDir = "build/perf/guest";
const adapter = "twill_perf/1";

type FixtureMap = Record<string, string>;
type CaseDef = {
  id: string;
  description: string;
  fixtures: string[];
  improvement?: Record<string, number>;
  reported?: string[];
};
type RankDef = { rank: string; issue: number | null; cases: CaseDef[] };
type Registry = { schema: number; fixtures: FixtureMap; ranks: RankDef[]; pending: RankDef[] };

type Measurement = {
  case: string;
  seed: number;
  units: Record<string, string>;
  counters: Record<string, number>;
  inputs: Record<string, string>;
  output_bytes: number;
};

type PostMergeCheck = {
  revision: string;
  baseline: Record<string, number>;
  improvement: Record<string, number>;
};
type Reference = {
  schema: number;
  rank: string;
  case: string;
  seed: number;
  units: Record<string, string>;
  inputs: Record<string, string>;
  limits: Record<string, number>;
  improvement?: Record<string, number>;
  reported?: string[];
  post_merge?: PostMergeCheck;
  output_digest: string;
  provenance: { revision: string; adapter: string; environment: string };
};

type Failure = { case: string; field: string; expected: unknown; actual: unknown };
type CaseResult = { failures: Failure[]; text: string | null; result: Record<string, unknown> | null };
type DockerResult = { status: number; stdout: string; stderr: string };
type DockerOptions = { cpus?: string | null; workdir?: string; timeoutMs?: number; image?: string };
type EnvironmentLock = {
  packages: Record<string, string>;
  probes: Record<string, string>;
  guest_flags: string[];
  host_build_type: string;
};

class Infra extends Error {}

let image = "";
let threadImage = "";
let registry: Registry;

function log(line: string) {
  process.stdout.write(line + "\n");
}

function sha256(data: string | Buffer): string {
  return createHash("sha256").update(data).digest("hex");
}

function readJson<T>(path: string): T {
  return JSON.parse(readFileSync(path, "utf8")) as T;
}

function sortedStrings(value: Record<string, string>): Record<string, string> {
  return Object.fromEntries(Object.entries(value).sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0)));
}

function sortedNumbers(value: Record<string, number>): Record<string, number> {
  return Object.fromEntries(Object.entries(value).sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0)));
}

function mergeInputs(fixtures: Record<string, string>, reported: Record<string, string>): Record<string, string> {
  for (const name of Object.keys(reported)) {
    if (name in fixtures) throw new Infra(`the case reported input ${name}, which is a fixture`);
  }
  return { ...fixtures, ...reported };
}

function sameKeys(expected: Record<string, unknown>, actual: Record<string, unknown>): boolean {
  const a = Object.keys(expected).sort();
  const b = Object.keys(actual).sort();
  return a.length === b.length && a.every((key, index) => key === b[index]);
}

function runDocker(command: string[], options: DockerOptions = {}): DockerResult {
  const args = [
    "run",
    "--rm",
    "--platform",
    "linux/amd64",
    "--mount",
    `type=bind,src=${root},dst=/work`,
    "-w",
    options.workdir ?? "/work",
    "-e",
    "LC_ALL=C.UTF-8",
    "-e",
    "TZ=UTC",
    "--network",
    "none",
  ];
  const uid = process.getuid?.();
  const gid = process.getgid?.();
  if (uid !== undefined && gid !== undefined) args.push("--user", `${uid}:${gid}`);
  if (options.cpus) args.push(`--cpus=${options.cpus}`);
  args.push(options.image ?? image, ...command);
  const result = spawnSync("docker", args, {
    encoding: "utf8",
    timeout: options.timeoutMs ?? 600_000,
    maxBuffer: 64 * 1024 * 1024,
  });
  if (result.error) throw new Infra(`cannot run docker: ${result.error.message}`);
  if (result.signal) throw new Infra(`docker did not finish within its bound: ${command.join(" ")}`);
  return { status: result.status ?? 2, stdout: result.stdout ?? "", stderr: result.stderr ?? "" };
}

function mustDocker(command: string[], what: string, options: DockerOptions = {}): string {
  const result = runDocker(command, options);
  if (result.status === 0) return result.stdout;
  const detail = (result.stderr || result.stdout).trim().split("\n").slice(-8).join("\n");
  throw new Infra(`${what} failed (exit ${result.status}): ${detail}`);
}

function checkDocker() {
  const result = spawnSync("docker", ["version", "--format", "{{.Server.Version}}"], { encoding: "utf8" });
  if (result.error) throw new Infra("Docker is required: install Docker, then rerun ./tools/perf");
  if (result.status !== 0) throw new Infra("Docker is not reachable: " + (result.stderr ?? "").trim());
}

function lockPath(): string {
  return join(perfDir, "environment.lock.json");
}

function environmentSeed(): string {
  return readFileSync(join(perfDir, "Dockerfile"), "utf8") + readFileSync(lockPath(), "utf8");
}

function environmentDigest(): string {
  return "sha256:" + sha256(environmentSeed());
}

function readLock(): EnvironmentLock {
  return readJson<EnvironmentLock>(lockPath());
}

function ensureImage() {
  checkDocker();
  image = `twill-perf:lock-${sha256(environmentSeed()).slice(0, 12)}`;
  buildImage(image, "Dockerfile", []);
}

function ensureThreadImage() {
  const seed = environmentSeed() + readFileSync(hostPath(registry.fixtures.helper_lanes_image), "utf8");
  threadImage = `twill-perf:threads-${sha256(seed).slice(0, 12)}`;
  buildImage(threadImage, basename(registry.fixtures.helper_lanes_image), ["--build-arg", `BASE=${image}`]);
}

function buildImage(tag: string, dockerfile: string, buildArgs: string[]) {
  if (spawnSync("docker", ["image", "inspect", tag], { encoding: "utf8" }).status === 0) return;
  log(`bootstrap: building ${tag} from tests/perf/${dockerfile}`);
  const result = spawnSync(
    "docker",
    ["build", "--platform", "linux/amd64", ...buildArgs, "-t", tag, "-f", join(perfDir, dockerfile), perfDir],
    { encoding: "utf8", timeout: 1_800_000, maxBuffer: 64 * 1024 * 1024 },
  );
  if (result.error) throw new Infra(`docker build failed: ${result.error.message}`);
  if (result.status !== 0) {
    const detail = (result.stderr || result.stdout).trim().split("\n").slice(-12).join("\n");
    throw new Infra(`docker build failed (exit ${result.status}): ${detail}`);
  }
}

function verifyEnvironment() {
  const lock = readLock();
  const packages = mustDocker(
    ["dpkg-query", "-W", "-f=${Package}=${Version}\n", ...Object.keys(lock.packages)],
    "environment package probe",
  );
  const actualPackages: Record<string, string> = {};
  for (const line of packages.split("\n")) {
    const at = line.indexOf("=");
    if (at > 0) actualPackages[line.slice(0, at)] = line.slice(at + 1);
  }
  for (const [name, version] of Object.entries(lock.packages)) {
    if (actualPackages[name] !== version) {
      throw new Infra(
        `environment lock mismatch: package ${name} expected ${version}, got ${actualPackages[name] ?? "missing"}`,
      );
    }
  }
  const probes: [string, string[]][] = [
    ["cxx", ["g++", "--version"]],
    ["arm_cxx", ["arm-linux-gnueabihf-g++", "--version"]],
    ["qemu", ["qemu-system-arm", "--version"]],
    ["cmake", ["cmake", "--version"]],
    ["ninja", ["ninja", "--version"]],
    ["glib", ["pkg-config", "--modversion", "glib-2.0"]],
  ];
  for (const [key, command] of probes) {
    const output = mustDocker(command, `environment probe ${command[0]}`).trim().split("\n")[0];
    if (output !== lock.probes[key]) {
      throw new Infra(`environment lock mismatch: ${command[0]} expected "${lock.probes[key]}", got "${output}"`);
    }
  }
}

function hostPath(relative: string): string {
  return join(root, relative);
}

function containerPath(relative: string): string {
  return "/work/" + relative;
}

function readRegistry(): Registry {
  registry = readJson<Registry>(join(perfDir, "registry.json"));
  if (registry.schema !== 1) throw new Infra("unsupported tests/perf/registry.json schema");
  for (const [name, path] of Object.entries(registry.fixtures)) {
    if (!path.startsWith("tests/perf/")) throw new Infra(`registry fixture ${name} is outside tests/perf`);
  }
  const seenRanks = new Set<string>();
  for (const entry of [...registry.ranks, ...registry.pending]) {
    if (!/^\d{2}$/.test(entry.rank)) throw new Infra(`registry rank ${entry.rank} is not two digits`);
    if (seenRanks.has(entry.rank)) throw new Infra(`registry rank ${entry.rank} is listed twice`);
    seenRanks.add(entry.rank);
  }
  for (const rankDef of registry.ranks) {
    if (!rankDef.cases.length) throw new Infra(`registered rank ${rankDef.rank} has no cases`);
    const cases = new Set<string>();
    for (const caseDef of rankDef.cases) {
      if (!caseDef.id || cases.has(caseDef.id)) throw new Infra(`rank ${rankDef.rank} has an empty or duplicate case`);
      cases.add(caseDef.id);
      for (const fixture of caseDef.fixtures) {
        if (!registry.fixtures[fixture]) throw new Infra(`case ${rankDef.rank}/${caseDef.id} names an unknown fixture ${fixture}`);
      }
    }
  }
  if (!registry.ranks.some(rank => rank.rank === "05" && rank.cases.some(entry => entry.id === "worker-waits")))
    throw new Infra("required case 05/worker-waits is missing");
  if (!registry.ranks.some(rank => rank.rank === "06" && rank.cases.some(entry => entry.id === "steady-voices")))
    throw new Infra("required case 06/steady-voices is missing");
  return registry;
}

function findRank(rank: string): RankDef {
  const found = registry.ranks.find((entry) => entry.rank === rank);
  if (found) return found;
  const pending = registry.pending.find((entry) => entry.rank === rank);
  if (pending) {
    process.stderr.write(`rank ${rank} is pending${pending.issue ? ` (owned by #${pending.issue})` : ""}; it is listed separately until its issue lands\n`);
    throw new CheckFailed();
  }
  throw new Infra(`rank ${rank} is not registered (see tests/perf/registry.json)`);
}

function selectedRanks(selector: string): RankDef[] {
  if (selector === "all") return [...registry.ranks].sort((a, b) => a.rank.localeCompare(b.rank));
  return [findRank(selector)];
}

class CheckFailed extends Error {}

function printFailures(failures: Failure[]) {
  for (const failure of failures) {
    log(
      `FAIL ${failure.case}: ${failure.field} expected ${JSON.stringify(failure.expected)} actual ${JSON.stringify(failure.actual)}`,
    );
  }
  for (const failure of failures) log("DIFF " + JSON.stringify(failure));
}

function referencePath(rank: string, caseId: string): string {
  return join(perfDir, "references", rank, `${caseId}.json`);
}

function loadReference(rank: string, caseId: string): { reference: Reference | null; hash: string; failures: Failure[] } {
  const path = referencePath(rank, caseId);
  if (!existsSync(path)) {
    return {
      reference: null,
      hash: "",
      failures: [{ case: `${rank}/${caseId}`, field: "reference", expected: "present", actual: "missing" }],
    };
  }
  const reference = readJson<Reference>(path);
  if (reference.schema !== 1) throw new Infra(`reference ${path} has an unsupported schema`);
  if (reference.provenance.adapter !== adapter)
    throw new Infra(`reference ${path} uses adapter ${reference.provenance.adapter}`);
  if (reference.provenance.environment !== environmentDigest())
    throw new Infra(`reference ${path} was frozen under another environment; regenerate it with ./tools/perf freeze`);
  return { reference, hash: "sha256:" + sha256(readFileSync(path)), failures: [] };
}

function prepare(cpus: string | null, selector = "all") {
  ensureImage();
  verifyEnvironment();
  if (selector === "18" || selector === "all") ensureThreadImage();
  build(cpus, selector);
}

function build(cpus: string | null, selector: string) {
  const lock = readLock();
  mustDocker(
    ["cmake", "-S", ".", "-B", buildDir, "-G", "Ninja", `-DCMAKE_BUILD_TYPE=${lock.host_build_type}`, "-DTWILL_PERF=ON"],
    "cmake configure",
    { cpus },
  );
  if (selector === "05") {
    mustDocker(["cmake", "--build", buildDir, "--target", "twill_workers", "-j", String(availableParallelism())], "build workers", { cpus });
    return;
  }
  mustDocker(["cmake", "--build", buildDir, "--target", "twill_perf", "-j", String(availableParallelism())], "build twill_perf", {
    cpus,
  });

  rmSync(hostPath(guestDir), { recursive: true, force: true });
  mkdirSync(hostPath(guestDir), { recursive: true });
  const cxx = [
    "arm-linux-gnueabihf-g++",
    ...lock.guest_flags,
    "-Isrc",
    "-Ithird_party/eurorack",
    "-c",
    "tests/perf/guest/main.cpp",
    "-o",
    `${guestDir}/main.o`,
  ];
  const cc = [
    "arm-linux-gnueabihf-gcc",
    "-O2",
    "-marm",
    "-mcpu=cortex-a15",
    "-mfpu=neon",
    "-mfloat-abi=hard",
    "-fno-stack-protector",
  ];
  mustDocker(cxx, "compile the guest kernel", { cpus });
  mustDocker([...cc, "-c", "tests/perf/guest/start.s", "-o", `${guestDir}/start.o`], "compile the guest startup", { cpus });
  mustDocker([...cc, "-c", "tests/perf/guest/semihost.c", "-o", `${guestDir}/semihost.o`], "compile the guest semihosting", {
    cpus,
  });
  mustDocker([...cc, "-c", "tests/perf/guest/runtime.c", "-o", `${guestDir}/runtime.o`], "compile the guest runtime", { cpus });
  mustDocker(
    [
      "arm-linux-gnueabihf-objcopy",
      "-I",
      "binary",
      "-O",
      "elf32-littlearm",
      "-B",
      "arm",
      "--rename-section",
      ".data=.rodata,alloc,load,readonly,data,contents",
      "--redefine-sym",
      "_binary_sampler_pcm_bin_start=perf_pcm_start",
      "--redefine-sym",
      "_binary_sampler_pcm_bin_end=perf_pcm_end",
      basename(registry.fixtures.sampler_pcm),
      containerPath(`${guestDir}/pcm.o`),
    ],
    "embed the PCM fixture",
    { cpus, workdir: containerPath(dirname(registry.fixtures.sampler_pcm)) },
  );
  mustDocker(
    ["arm-linux-gnueabihf-g++", "-nostdlib", "-T", "tests/perf/guest/guest.ld", "-o", `${guestDir}/guest.elf`, `${guestDir}/start.o`, `${guestDir}/semihost.o`, `${guestDir}/runtime.o`, `${guestDir}/main.o`, `${guestDir}/pcm.o`],
    "link the guest",
    { cpus },
  );

  const cflags = mustDocker(["pkg-config", "--cflags", "glib-2.0"], "read the glib compile flags", { cpus }).trim();
  mustDocker(
    ["gcc", "-O2", "-shared", "-fPIC", "-o", `${guestDir}/insn_plugin.so`, "tests/perf/plugin/insn_plugin.c", ...cflags.split(/\s+/).filter(Boolean)],
    "build the instruction counter plugin",
    { cpus },
  );

  mkdirSync(hostPath(`${guestDir}/pluck`), { recursive: true });
  const pluckTape = registry.fixtures.pluck_tape;
  mustDocker(
    [
      "arm-linux-gnueabihf-objcopy",
      "-I",
      "binary",
      "-O",
      "elf32-littlearm",
      "-B",
      "arm",
      "--rename-section",
      ".data=.rodata,alloc,load,readonly,data,contents",
      "--redefine-sym",
      "_binary_pluck_tape_bin_start=perf_pluck_start",
      "--redefine-sym",
      "_binary_pluck_tape_bin_end=perf_pluck_end",
      basename(pluckTape),
      containerPath(`${guestDir}/pluck/tape.o`),
    ],
    "embed the pluck tape fixture",
    { cpus, workdir: containerPath(dirname(pluckTape)) },
  );
  mustDocker(
    ["sh", "tests/perf/guest/build-pluck.sh", `${guestDir}/pluck`, ...lock.guest_flags],
    "build the pluck guest",
    { cpus },
  );

  const symbols = mustDocker(["arm-linux-gnueabihf-nm", `${guestDir}/guest.elf`], "read the guest symbols", { cpus });
  let start = "";
  let end = "";
  for (const line of symbols.split("\n")) {
    const parts = line.trim().split(/\s+/);
    if (parts.length === 3 && parts[2] === "__perf_kernel_start") start = parts[0];
    if (parts.length === 3 && parts[2] === "__perf_kernel_end") end = parts[0];
  }
  if (!start || !end || BigInt("0x" + end) <= BigInt("0x" + start))
    throw new Infra("the guest kernel region symbols are missing; the measurement region is invalid");

  const disassembly = mustDocker(
    ["arm-linux-gnueabihf-objdump", "-d", "--section=.perf_kernel", `${guestDir}/guest.elf`],
    "inspect the guest kernel region",
    { cpus },
  );
  for (const line of disassembly.split("\n")) {
    if (/\sblx?(?:eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?\s/.test(line))
      throw new Infra(`the guest kernel region contains a call: ${line.trim()}`);
  }

  writeFileSync(
    hostPath(`${guestDir}/manifest.txt`),
    [
      `elf=${containerPath(`${guestDir}/guest.elf`)}`,
      `plugin=${containerPath(`${guestDir}/insn_plugin.so`)}`,
      `start=0x${start}`,
      `end=0x${end}`,
      "",
    ].join("\n"),
  );

  writeKernelManifest("pluck/pluck", "pluck-manifest", cpus);
  const pad = `${guestDir}/pad`;
  mkdirSync(hostPath(pad), { recursive: true });
  const tape = registry.fixtures.pad_tape;
  mustDocker([
    "arm-linux-gnueabihf-objcopy", "-I", "binary", "-O", "elf32-littlearm", "-B", "arm",
    "--redefine-sym", "_binary_pad_tape_bin_start=perf_pad_start",
    "--redefine-sym", "_binary_pad_tape_bin_end=perf_pad_end",
    basename(tape), containerPath(`${pad}/tape.o`),
  ], "embed Pad tape", { cpus, workdir: containerPath(dirname(tape)) });
  for (const [index, name] of ["held", "sweep", "chord"].entries()) {
    mustDocker([
      "arm-linux-gnueabihf-g++", ...lock.guest_flags, "-DTEST", `-DPAD_CASE=${index}`, "-Ithird_party/eurorack",
      "-fno-builtin", "-static", "-no-pie", "-nostdlib", "-Wl,--gc-sections", "-T", "tests/perf/guest/pluck.ld",
      "-o", `${pad}/${name}.elf`, `${guestDir}/start.o`, `${guestDir}/semihost.o`, `${guestDir}/pluck/runtime.o`,
      "tests/perf/guest/pad.cpp", `${pad}/tape.o`, "-lgcc",
    ], `build Pad ${name}`, { cpus });
    writeKernelManifest(`pad/${name}`, `pad/${name}`, cpus);
  }
  const chords = `${guestDir}/chords`;
  mkdirSync(hostPath(chords), { recursive: true });
  const chordsTape = registry.fixtures.chords_tape;
  mustDocker([
    "arm-linux-gnueabihf-objcopy", "-I", "binary", "-O", "elf32-littlearm", "-B", "arm",
    "--redefine-sym", "_binary_chords_tape_bin_start=perf_chords_start",
    "--redefine-sym", "_binary_chords_tape_bin_end=perf_chords_end",
    basename(chordsTape), containerPath(`${chords}/tape.o`),
  ], "embed Chords tape", { cpus, workdir: containerPath(dirname(chordsTape)) });
  mustDocker(
    ["sh", "tests/perf/guest/build-chords.sh", chords, `${guestDir}/pluck`, ...lock.guest_flags],
    "build Chords guest",
    { cpus },
  );
  for (const name of ["held", "changing", "held_auto", "changing_auto"]) {
    writeKernelManifest(`chords/${name}`, `chords/${name}`, cpus);
  }

  const equiv = `${guestDir}/audio-equivalence`;
  mkdirSync(hostPath(equiv), { recursive: true });
  const equivTape = registry.fixtures.audio_equiv_tape;
  for (const variant of ["scalar", "vector"]) {
    const dir = `${equiv}/${variant}`;
    mkdirSync(hostPath(dir), { recursive: true });
    mustDocker([
      "arm-linux-gnueabihf-objcopy", "-I", "binary", "-O", "elf32-littlearm", "-B", "arm",
      "--rename-section", ".data=.rodata,alloc,load,readonly,data,contents",
      "--redefine-sym", "_binary_equiv_tape_bin_start=perf_equiv_start",
      "--redefine-sym", "_binary_equiv_tape_bin_end=perf_equiv_end",
      basename(equivTape), containerPath(`${dir}/tape.o`),
    ], "embed audio equivalence tape", { cpus, workdir: containerPath(dirname(equivTape)) });
    const flags =
      variant === "vector" ? lock.guest_flags : lock.guest_flags.filter((flag) => flag !== "-DTWILL_VITA_NEON=1");
    mustDocker(
      ["sh", "tests/perf/guest/build-audio-equiv.sh", dir, ...flags],
      `build audio equivalence ${variant} guest`,
      { cpus, timeoutMs: 600_000 },
    );
  }

  if (selector === "18" || selector === "all") {
    const helperLanes = `${guestDir}/helper-lanes`;
    mkdirSync(hostPath(helperLanes), { recursive: true });
    mustDocker(
      ["sh", "tests/perf/guest/build-helper-lanes.sh", helperLanes, `${equiv}/vector/objs`, ...lock.guest_flags],
      "build helper lanes guest",
      { cpus },
    );
    const chordWake = `${guestDir}/chord-wake`;
    mkdirSync(hostPath(chordWake), { recursive: true });
    mustDocker(
      ["sh", "tests/perf/guest/build-chord-wake.sh", chordWake, `${equiv}/vector/objs`, ...lock.guest_flags],
      "build chord wake guest",
      { cpus },
    );
    for (const variant of ["scalar", "vector"]) {
      const bounds = `${guestDir}/kernel-bounds/${variant}`;
      mkdirSync(hostPath(bounds), { recursive: true });
      const flags =
        variant === "vector" ? lock.guest_flags : lock.guest_flags.filter((flag) => flag !== "-DTWILL_VITA_NEON=1");
      mustDocker(
        ["sh", "tests/perf/guest/build-kernel-bounds.sh", bounds, `${equiv}/${variant}/objs`, ...flags],
        `build kernel bounds ${variant} guest`,
        { cpus },
      );
    }
  }

  const samplerMix = `${guestDir}/sampler-mix`;
  mkdirSync(hostPath(samplerMix), { recursive: true });
  const samplerMixTape = registry.fixtures.sampler_mix_tape;
  mustDocker([
    "arm-linux-gnueabihf-objcopy", "-I", "binary", "-O", "elf32-littlearm", "-B", "arm",
    "--rename-section", ".data=.rodata,alloc,load,readonly,data,contents", "--set-section-alignment", ".data=8",
    "--redefine-sym", "_binary_sampler_mix_tape_bin_start=perf_sampler_mix_start",
    "--redefine-sym", "_binary_sampler_mix_tape_bin_end=perf_sampler_mix_end",
    basename(samplerMixTape), containerPath(`${samplerMix}/tape.o`),
  ], "embed sampler mix tape", { cpus, workdir: containerPath(dirname(samplerMixTape)) });
  mustDocker(
    ["sh", "tests/perf/guest/build-sampler-mix.sh", samplerMix, guestDir, ...lock.guest_flags],
    "build sampler mix guest",
    { cpus },
  );
  for (const source of ["mono", "stereo"]) {
    writeKernelManifest(`sampler-mix/${source}`, `sampler-mix/${source}_interpolation`, cpus, "perf_interpolation");
    writeKernelManifest(`sampler-mix/${source}`, `sampler-mix/${source}_mixing`, cpus, "perf_mix");
  }
  for (const name of ["edges", "overread"])
    writeKernelManifest(`sampler-mix/${name}`, `sampler-mix/${name}`, cpus, "perf_interpolation");
}

function writeKernelManifest(kernel: string, manifest: string, cpus: string | null, region = "perf_kernel") {
  const elf = `${guestDir}/${kernel}.elf`;
  const symbols = mustDocker(["arm-linux-gnueabihf-nm", elf], `read ${kernel} symbols`, { cpus });
  let start = "";
  let end = "";
  let begin = "";
  let stop = "";
  const guardStarts = new Map<string, string>();
  const guardEnds = new Map<string, string>();
  for (const line of symbols.split("\n")) {
    const parts = line.trim().split(/\s+/);
    if (parts.length !== 3) continue;
    if (parts[2] === `__${region}_start`) start = parts[0];
    if (parts[2] === `__${region}_end`) end = parts[0];
    if (parts[2] === "pluck_begins") begin = parts[0];
    if (["pad_measured", "chords_measured", "sampler_measured", "pluck_measured"].includes(parts[2])) stop = parts[0];
    const guard = parts[2].match(/^__guard_(\w+)_(start|end)$/);
    if (guard) (guard[2] === "start" ? guardStarts : guardEnds).set(guard[1], parts[0]);
  }
  const startAddress = parseInt(start, 16);
  const endAddress = parseInt(end, 16);
  const samplerMix = kernel.startsWith("sampler-mix/");
  if (samplerMix && (guardStarts.size !== 3 || guardEnds.size !== 3))
    throw new Infra(`${kernel}: missing guard regions`);
  const needsStop = kernel.startsWith("pad/") || kernel.startsWith("chords/") || kernel === "pluck/pluck" || samplerMix;
  if (!(endAddress > startAddress) || (needsStop && !stop) || (kernel === "pluck/pluck" && !begin))
    throw new Infra(`${kernel}: missing or invalid kernel measurement boundaries`);
  const disassembly = mustDocker(
    ["arm-linux-gnueabihf-objdump", "-d", `--section=.${region}`, elf],
    `inspect the ${kernel} guest kernel region`,
    { cpus },
  );
  for (const line of disassembly.split("\n")) {
    const match = line.match(/^\s*[0-9a-f]+:\s+(?:[0-9a-f]{8}\s+)+(\S+)(?:\s+(.*))?$/i);
    if (!match) continue;
    const mnemonic = match[1].toLowerCase();
    if (!/^blx?(?:eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?$/.test(mnemonic)) continue;
    const operand = (match[2] ?? "").trim();
    if (mnemonic.startsWith("blx") && /^(?:r\d+|sl|fp|ip|lr|pc|sp)$/.test(operand)) continue;
    const target = operand.match(/^([0-9a-f]+)\b/i);
    if (!target) throw new Infra(`${kernel} has a call without a static target: ${line.trim()}`);
    const address = parseInt(target[1], 16);
    if (!(address >= startAddress && address < endAddress))
      throw new Infra(`${kernel} calls outside its marked region: ${line.trim()}`);
  }
  writeFileSync(
    hostPath(`${guestDir}/${manifest}.txt`),
    [
      `elf=${containerPath(elf)}`,
      `stop=0x${stop}`,
      ...(begin ? [`begin=0x${begin}`] : []),
      ...(kernel === "pluck/pluck" ? [`engine_elf=${containerPath(`${guestDir}/pluck/engine.elf`)}`] : []),
      `plugin=${containerPath(`${guestDir}/insn_plugin.so`)}`,
      `start=0x${start}`,
      `end=0x${end}`,
      ...[...guardStarts].map(([name, address]) => `guard=0x${address}:0x${guardEnds.get(name)}`),
      "",
    ].join("\n"),
  );
}

function fixtureHashes(caseDef: CaseDef, overrides: Record<string, string>): { inputs: Record<string, string>; missing: string[] } {
  const inputs: Record<string, string> = {};
  const missing: string[] = [];
  for (const name of caseDef.fixtures) {
    const relative = overrides[name] ?? registry.fixtures[name];
    if (!relative) throw new Infra(`registry has no fixture named ${name}`);
    const path = hostPath(relative);
    if (!existsSync(path)) {
      missing.push(name);
      continue;
    }
    inputs[name] = "sha256:" + sha256(readFileSync(path));
  }
  return { inputs, missing };
}

function caseTimeoutMs(caseDef: CaseDef): number {
  return caseDef.id === "helper-lanes" ? 600_000 : 180_000;
}

function caseImage(caseDef: CaseDef): string {
  return ["helper-lanes", "chord-wake", "kernel-bounds"].includes(caseDef.id) ? threadImage : image;
}

function caseArguments(caseDef: CaseDef, overrides: Record<string, string>): string[] {
  const args: string[] = [];
  if (caseDef.id === "pad") args.push("--guest", containerPath(`${guestDir}/pad`));
  if (caseDef.id === "chords") {
    args.push("--guest", containerPath(`${guestDir}/chords`));
    args.push("--expected", containerPath(overrides.chords_expected ?? registry.fixtures.chords_expected));
  }
  if (caseDef.id === "sampler-mix") {
    args.push("--guest", containerPath(`${guestDir}/sampler-mix`));
    args.push("--expected", containerPath(overrides.sampler_mix_expected ?? registry.fixtures.sampler_mix_expected));
  }
  if (caseDef.id === "chords-demo") {
    args.push("--expected", containerPath(overrides.chords_demo_expected ?? registry.fixtures.chords_demo_expected));
  }
  if (caseDef.id === "queue") {
    args.push("--tape", containerPath(overrides.queue_tape ?? registry.fixtures.queue_tape));
    args.push("--project", containerPath(overrides.queue_project ?? registry.fixtures.queue_project));
  }
  if (caseDef.id === "audio-kernel") {
    args.push("--pcm", containerPath(overrides.sampler_pcm ?? registry.fixtures.sampler_pcm));
    args.push("--guest", containerPath(`${guestDir}/manifest.txt`));
  }
  if (caseDef.id === "render-trace") {
    args.push("--tape", containerPath(overrides.render_tape ?? registry.fixtures.render_tape));
    args.push("--expected", containerPath(overrides.render_expected ?? registry.fixtures.render_expected));
  }
  if (caseDef.id === "dispatch") {
    args.push("--tape", containerPath(overrides.dispatch_tape ?? registry.fixtures.dispatch_tape));
    args.push("--demo", containerPath(overrides.demo_costs ?? registry.fixtures.demo_costs));
    args.push("--expected", containerPath(overrides.dispatch_expected ?? registry.fixtures.dispatch_expected));
  }
  if (caseDef.id === "subdivision") {
    args.push("--tape", containerPath(overrides.subdivision_tape ?? registry.fixtures.subdivision_tape));
    args.push("--expected", containerPath(overrides.subdivision_expected ?? registry.fixtures.subdivision_expected));
  }
  if (caseDef.id === "audio-equivalence") {
    args.push("--fixture", containerPath(overrides.audio_equiv_tape ?? registry.fixtures.audio_equiv_tape));
    args.push("--expected", containerPath(overrides.audio_equiv_expected ?? registry.fixtures.audio_equiv_expected));
    args.push("--guest", containerPath(`${guestDir}/audio-equivalence`));
  }
  if (caseDef.id === "helper-lanes") args.push("--guest", containerPath(`${guestDir}/helper-lanes`));
  if (caseDef.id === "chord-wake") args.push("--guest", containerPath(`${guestDir}/chord-wake`));
  if (caseDef.id === "kernel-bounds") args.push("--guest", containerPath(`${guestDir}/kernel-bounds`));
  if (caseDef.id === "pluck") {
    args.push("--tape", containerPath(overrides.pluck_tape ?? registry.fixtures.pluck_tape));
    args.push("--expected", containerPath(overrides.pluck_expected ?? registry.fixtures.pluck_expected));
    args.push("--guest", containerPath(`${guestDir}/pluck-manifest.txt`));
  }
  if (caseDef.id === "pluck-master") {
    args.push("--expected", containerPath(overrides.pluck_master_expected ?? registry.fixtures.pluck_master_expected));
  }
  if (caseDef.id === "pluck-song") {
    args.push("--project", containerPath(overrides.pluck_song ?? registry.fixtures.pluck_song));
    args.push("--expected", containerPath(overrides.pluck_song_expected ?? registry.fixtures.pluck_song_expected));
  }
  if (caseDef.id === "worker-waits") {
    args.push("--tape", containerPath(overrides.worker_tape ?? registry.fixtures.worker_tape));
    args.push("--expected", containerPath(overrides.worker_expected ?? registry.fixtures.worker_expected));
  }
  if (caseDef.id === "realtime-audio") {
    args.push("--tape", containerPath(overrides.realtime_tape ?? registry.fixtures.realtime_tape));
    args.push("--expected", containerPath(overrides.realtime_expected ?? registry.fixtures.realtime_expected));
  }
  if (caseDef.id === "steady-voices") {
    args.push("--tape", containerPath(overrides.steady_tape ?? registry.fixtures.steady_tape));
    args.push("--expected", containerPath(overrides.steady_expected ?? registry.fixtures.steady_expected));
  }
  return args;
}

function compare(reference: Reference, measurement: Measurement, inputs: Record<string, string>, digest: string, outputBytes: number): Failure[] {
  const failures: Failure[] = [];
  const id = `${reference.rank}/${reference.case}`;
  const fail = (field: string, expected: unknown, actual: unknown) => failures.push({ case: id, field, expected, actual });

  if (measurement.case !== reference.case) fail("case", reference.case, measurement.case);
  if (measurement.seed !== reference.seed) fail("seed", reference.seed, measurement.seed);
  if (!sameKeys(reference.units, measurement.units)) fail("units", Object.keys(reference.units).sort(), Object.keys(measurement.units).sort());
  else {
    for (const [name, unit] of Object.entries(reference.units)) {
      if (measurement.units[name] !== unit) fail(`units.${name}`, unit, measurement.units[name]);
    }
  }
  if (!sameKeys(reference.inputs, inputs)) fail("inputs", Object.keys(reference.inputs).sort(), Object.keys(inputs).sort());
  else {
    for (const [name, hash] of Object.entries(reference.inputs)) {
      if (inputs[name] !== hash) fail(`inputs.${name}`, hash, inputs[name]);
    }
  }
  if (!sameKeys(reference.limits, measurement.counters))
    fail("counters", Object.keys(reference.limits).sort(), Object.keys(measurement.counters).sort());
  else {
    const reported = new Set(reference.reported ?? []);
    const improvement = reference.improvement ?? {};
    if (measurement.case === "worker-waits") {
      const fields = ["notifications", "wake_locks", "parks", "idle_polls", "failed_claims"];
      const baseline = reference.limits.total;
      if (!Number.isSafeInteger(baseline) || baseline <= 0 || !Number.isSafeInteger(baseline * 50))
        fail("limits.total", "positive integer safe to scale", baseline ?? "missing");
      if (improvement.total !== 50 || reported.has("total")) fail("improvement.total", 50, improvement.total ?? "missing");
      for (const values of [reference.limits, measurement.counters]) {
        const sum = fields.reduce((total, key) => total + values[key], 0);
        if (!Number.isSafeInteger(sum) || sum <= 0 || sum !== values.total) fail("operation sum", sum, values.total);
      }
      const c = measurement.counters;
      if (c.transitions > 200) fail("counters.transitions", 200, c.transitions);
      if (c.idle_polls !== 0) fail("counters.idle_polls", 0, c.idle_polls);
    }
    if (measurement.case === "steady-voices") {
      const fixedNames = [
        "constant_parameter_evaluations",
        "constant_macro_param_evaluations",
        "constant_filter_evaluations",
        "changed_parameter_evaluations",
        "changed_macro_param_evaluations",
        "changed_filter_evaluations",
      ];
      if ([...reported].sort().join(",") !== [...fixedNames].sort().join(","))
        fail("reported", fixedNames.join(","), [...reported].join(","));
      const caps: Record<string, number> = {};
      for (const name of fixedNames) caps[name] = name.startsWith("constant_") ? 1 : 4;
      for (const [name, cap] of Object.entries(caps)) {
        const count = measurement.counters[name];
        if (!Number.isSafeInteger(count) || count > cap) fail(`counters.${name}`, cap, count ?? "missing");
      }
    }
    if (measurement.case === "sampler-mix") {
      const parts = ["mono_interpolation", "mono_mixing", "stereo_interpolation", "stereo_mixing"];
      const sums: Record<string, string[]> = {
        interpolation: ["mono_interpolation", "stereo_interpolation"],
        mixing: ["mono_mixing", "stereo_mixing"],
        mono: ["mono_interpolation", "mono_mixing"],
        stereo: ["stereo_interpolation", "stereo_mixing"],
        total: parts,
      };
      if ([...reported].sort().join(",") !== parts.join(",")) fail("reported", parts.join(","), [...reported].join(","));
      for (const [name, members] of Object.entries(sums)) {
        const percent = name === "total" ? 70 : 80;
        if (improvement[name] !== percent) fail(`improvement.${name}`, percent, improvement[name] ?? "missing");
        for (const [field, values] of [["limits", reference.limits], ["counters", measurement.counters]] as const) {
          const sum = members.reduce((total, member) => total + values[member], 0);
          if (!Number.isSafeInteger(sum * 100) || sum <= 0 || sum !== values[name])
            fail(`${field}.${name}`, Number.isSafeInteger(sum) ? sum : "positive integer safe to scale", values[name] ?? "missing");
        }
      }
      if (reference.limits.edge_guard_reads !== 0) fail("limits.edge_guard_reads", 0, reference.limits.edge_guard_reads);
      if (failures.length) return failures;
    }
    if (measurement.case === "pad" || measurement.case === "chords") {
      if (reported.size) fail("reported", "none", [...reported].join(","));
      const names = measurement.case === "pad"
        ? ["held", "sweep", "chord", "total"]
        : ["held", "changing", "held_auto", "changing_auto", "total"];
      for (const name of names) {
        const percent = name === "total" ? 70 : 80;
        if (improvement[name] !== percent) fail(`improvement.${name}`, percent, improvement[name] ?? "missing");
        const limit = reference.limits[name];
        const count = measurement.counters[name];
        if (!Number.isSafeInteger(limit) || limit <= 0 || !Number.isSafeInteger(limit * percent))
          fail(`limits.${name}`, "positive integer safe to scale", limit ?? "missing");
        if (!Number.isSafeInteger(count) || count <= 0 || !Number.isSafeInteger(count * 100))
          fail(`counters.${name}`, "positive integer safe to scale", count ?? "missing");
      }
      if (failures.length) return failures;
    }
    for (const [name, limit] of Object.entries(reference.limits)) {
      if (reported.has(name)) continue;
      const percent = improvement[name];
      if (percent !== undefined) {
        const allowed = Math.floor((limit * percent) / 100);
        if (measurement.counters[name] * 100 > limit * percent)
          fail(`counters.${name}`, allowed, measurement.counters[name]);
      } else if (measurement.counters[name] !== limit) {
        fail(`counters.${name}`, limit, measurement.counters[name]);
      }
    }
  }
  if (reference.post_merge) {
    for (const [name, baseline] of Object.entries(reference.post_merge.baseline)) {
      const percent = reference.post_merge.improvement[name];
      if (!Number.isSafeInteger(percent) || percent <= 0 || !Number.isSafeInteger(baseline) || baseline <= 0) {
        fail(`post_merge.${name}`, "positive integer baseline and improvement", {
          baseline,
          improvement: percent ?? "missing",
        });
        continue;
      }
      const allowed = Math.floor((baseline * percent) / 100);
      const count = measurement.counters[name];
      if (count * 100 > baseline * percent && !failures.some((entry) => entry.field === `counters.${name}`))
        fail(`counters.${name}`, allowed, count);
    }
  }
  if (digest !== reference.output_digest) fail("output_digest", reference.output_digest, digest);
  if (outputBytes !== measurement.output_bytes) fail("output_bytes", measurement.output_bytes, outputBytes);
  return failures;
}

function canonicalResult(
  reference: Reference,
  referenceHash: string,
  measurement: Measurement,
  inputs: Record<string, string>,
  digest: string,
  failures: Failure[],
): Record<string, unknown> {
  return {
    schema: 1,
    rank: reference.rank,
    case: reference.case,
    seed: measurement.seed,
    units: sortedStrings(measurement.units),
    inputs: sortedStrings(inputs),
    counters: sortedNumbers(measurement.counters),
    limits: sortedNumbers(reference.limits),
    ...(reference.improvement ? { improvement: sortedNumbers(reference.improvement) } : {}),
    ...(reference.reported ? { reported: [...reference.reported].sort() } : {}),
    ...(reference.post_merge
      ? {
          post_merge: {
            revision: reference.post_merge.revision,
            baseline: sortedNumbers(reference.post_merge.baseline),
            improvement: sortedNumbers(reference.post_merge.improvement),
          },
        }
      : {}),
    output_digest: digest,
    reference: { revision: reference.provenance.revision, sha256: referenceHash },
    ...(measurement.case === "worker-waits" ? { operation_limit: Math.floor(reference.limits.total / 2) } : {}),
    verdict: failures.length ? "fail" : "pass",
  };
}

function runCase(
  rankDef: RankDef,
  caseDef: CaseDef,
  options: { resultsDir: string; cpus: string | null; inject?: string; overrides?: Record<string, string> },
): CaseResult {
  const reference = loadReference(rankDef.rank, caseDef.id);
  if (!reference.reference) return { failures: reference.failures, text: null, result: null };
  const overrides = options.overrides ?? {};
  const fixtures = fixtureHashes(caseDef, overrides);
  const missingFailures: Failure[] = fixtures.missing.map((name) => ({
    case: `${rankDef.rank}/${caseDef.id}`,
    field: `inputs.${name}`,
    expected: reference.reference!.inputs[name] ?? "present",
    actual: "missing",
  }));
  if (missingFailures.length) return { failures: missingFailures, text: null, result: null };

  const outputRelative = `${options.resultsDir}/${rankDef.rank}/${caseDef.id}.bin`;
  const resultRelative = `${options.resultsDir}/${rankDef.rank}/${caseDef.id}.json`;
  mkdirSync(dirname(hostPath(outputRelative)), { recursive: true });
  rmSync(hostPath(outputRelative), { force: true });
  const args = [
    containerPath(`${buildDir}/${caseDef.id === "worker-waits" ? "twill_workers" : "twill_perf"}`),
    caseDef.id,
    "--output",
    containerPath(outputRelative),
    ...caseArguments(caseDef, overrides),
  ];
  if (options.inject) args.push("--inject", options.inject);
  const result = runDocker(args, { cpus: options.cpus, timeoutMs: caseTimeoutMs(caseDef), image: caseImage(caseDef) });
  if (result.status === 2) throw new Infra(`${rankDef.rank}/${caseDef.id}: ${result.stderr.trim()}`);
  if (result.status !== 0 && result.status !== 1) {
    const detail = (result.stderr || result.stdout).trim();
    throw new Infra(`${rankDef.rank}/${caseDef.id}: exited ${result.status} without a measurement: ${detail}`);
  }
  if (result.status === 1) {
    return {
      failures: [
        {
          case: `${rankDef.rank}/${caseDef.id}`,
          field: "case",
          expected: "a completed measurement",
          actual: result.stderr.trim() || `exit ${result.status}`,
        },
      ],
      text: null,
      result: null,
    };
  }

  let measurement: Measurement;
  try {
    measurement = JSON.parse(result.stdout.trim()) as Measurement;
  } catch {
    throw new Infra(`${rankDef.rank}/${caseDef.id}: the case did not print a measurement: ${result.stdout.trim()}`);
  }
  const outputHostPath = hostPath(outputRelative);
  if (!existsSync(outputHostPath)) throw new Infra(`${rankDef.rank}/${caseDef.id}: the case wrote no output file`);
  const output = readFileSync(outputHostPath);
  const digest = "sha256:" + sha256(output);
  const inputs = sortedStrings(mergeInputs(fixtures.inputs, measurement.inputs));
  const failures = compare(reference.reference, measurement, inputs, digest, output.length);
  const resultObject = canonicalResult(reference.reference, reference.hash, measurement, inputs, digest, failures);
  if (caseDef.id === "pad" || caseDef.id === "chords" || caseDef.id === "sampler-mix") {
    resultObject.audio_fnv1a64 = Object.fromEntries(output.toString().trim().split("\n").map(line => line.split("=")));
  }
  const text = JSON.stringify(resultObject, null, 2) + "\n";
  mkdirSync(dirname(hostPath(resultRelative)), { recursive: true });
  writeFileSync(hostPath(resultRelative), text);
  return { failures, text, result: resultObject };
}

function runRanks(selector: string, resultsDir: string, cpus: string | null): { failures: Failure[]; texts: Map<string, string> } {
  const failures: Failure[] = [];
  const texts = new Map<string, string>();
  for (const rankDef of selectedRanks(selector)) {
    for (const caseDef of rankDef.cases) {
      const run = runCase(rankDef, caseDef, { resultsDir, cpus });
      if (run.failures.length) failures.push(...run.failures);
      if (run.text) texts.set(`${rankDef.rank}/${caseDef.id}`, run.text);
      const id = `${rankDef.rank}/${caseDef.id}`;
      log(`${run.failures.length ? "FAIL" : "PASS"} ${id}${run.result ? ` ${String(run.result.output_digest)}` : ""}`);
    }
  }
  return { failures, texts };
}

function printPending() {
  log(`PENDING ranks: ${registry.pending.map((entry) => entry.rank).join(" ")}`);
}

function commandCheck(selector: string, cpus: string | null) {
  prepare(cpus, selector);
  printPending();
  const { failures } = runRanks(selector, "build/perf/results", cpus);
  if (failures.length) {
    printFailures(failures);
    throw new CheckFailed();
  }
  log(`check ${selector}: passed`);
}

type Load = { children: ReturnType<typeof spawn>[]; ready: Promise<void> };

function startLoad(): Load {
  const count = Math.max(1, availableParallelism());
  const children: ReturnType<typeof spawn>[] = [];
  let settled = false;
  let settle: (error?: Error) => void = () => {};
  const ready = new Promise<void>((resolvePromise, rejectPromise) => {
    const timer = setTimeout(() => {
      if (settled) return;
      settled = true;
      rejectPromise(new Infra("the load generator did not start within 10 seconds"));
    }, 10_000);
    settle = (error?: Error) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      if (error) rejectPromise(error);
      else resolvePromise();
    };
  });
  let started = 0;
  for (let i = 0; i < count; ++i) {
    const child = spawn(process.execPath, ["-e", "process.stdout.write('ready\\n'); for (;;) {}"], {
      stdio: ["ignore", "pipe", "ignore"],
    });
    child.on("error", (error) => settle(new Infra(`cannot start the load generator: ${error.message}`)));
    child.stdout?.on("data", () => {
      started++;
      if (started === count) settle();
    });
    children.push(child);
  }
  return { children, ready };
}

function stopLoad(load: Load) {
  for (const child of load.children) {
    child.kill("SIGKILL");
    child.stdout?.destroy();
  }
}

async function commandVerify(selector: string, cpus: string | null) {
  prepare(cpus, selector);
  printPending();
  if (selector === "05" || selector === "all") checkWorkerLimits();
  if (selector === "07" || selector === "all") checkSamplerMixLimits();
  const runs: Map<string, string>[] = [];
  for (let index = 0; index < 6; ++index) {
    const resultsDir = `build/perf/verify/run-${index}`;
    rmSync(hostPath(resultsDir), { recursive: true, force: true });
    let load: Load | null = null;
    try {
      if (index >= 3) {
        load = startLoad();
        await load.ready;
      }
      const { failures, texts } = runRanks(selector, resultsDir, cpus);
      if (failures.length) {
        printFailures(failures);
        throw new CheckFailed();
      }
      runs.push(texts);
    } finally {
      if (load) stopLoad(load);
    }
  }
  let failures: Failure[] = [];
  for (const key of runs[0].keys()) {
    const first = runs[0].get(key)!;
    for (let index = 1; index < runs.length; ++index) {
      const other = runs[index].get(key)!;
      if (other !== first) {
        failures.push({
          case: key,
          field: `run_${index + 1}`,
          expected: "sha256:" + sha256(first),
          actual: "sha256:" + sha256(other),
        });
      }
    }
  }
  if (failures.length) {
    printFailures(failures);
    throw new CheckFailed();
  }
  for (const [key, text] of runs[0]) log(`RESULT ${key} sha256:${sha256(text)} pass`);
  log(`verify ${selector}: six runs matched byte for byte`);
}

type ExpectedDifference = { field: string; expected?: unknown; actual?: unknown; differs?: boolean };
type Control = {
  name: string;
  rank: string;
  caseId: string;
  inject?: string;
  overrides?: Record<string, string>;
  expected: (reference: Reference) => ExpectedDifference[];
};

function hasExpected(failures: Failure[], expected: ExpectedDifference): boolean {
  return failures.some((failure) => {
    if (failure.field !== expected.field) return false;
    if ("expected" in expected && failure.expected !== expected.expected) return false;
    if ("actual" in expected && failure.actual !== expected.actual) return false;
    if (expected.differs && failure.actual === failure.expected) return false;
    return true;
  });
}

function checkPadLimits() {
  const { reference } = loadReference("03", "pad");
  if (!reference) throw new Infra("missing Pad reference");
  const limits = { held: 3934133, sweep: 6067831, chord: 12134396, total: 19369315 };
  const check = (counters: Record<string, number>, baseline = reference) =>
    compare(baseline, { ...reference, counters, output_bytes: 0 }, reference.inputs, reference.output_digest, 0);
  if (check(limits).length) throw new Infra("Pad rejected the largest allowed counts");
  for (const [name, limit] of Object.entries(limits)) {
    const excess = { ...limits, [name]: limit + 1 };
    const malformed = structuredClone(reference);
    Object.assign(malformed.limits, { [name]: "missing" });
    if (!hasExpected(check(excess, malformed), { field: `limits.${name}`, actual: "missing" }))
      throw new Infra(`Pad accepted a malformed ${name} budget`);
    const bypass = check(excess, { ...reference, reported: [name] });
    if (!hasExpected(bypass, { field: "reported", expected: "none", actual: name }))
      throw new Infra(`Pad accepted a report-only ${name} budget`);
    const failures = check(excess);
    if (failures.length !== 1 || !hasExpected(failures, { field: `counters.${name}`, expected: limit, actual: limit + 1 }))
      throw new Infra(`Pad ${name} failed its one-instruction control`);
    log("DIFF " + JSON.stringify(failures[0]));
  }
}

function checkChordsLimits() {
  const { reference } = loadReference("04", "chords");
  if (!reference) throw new Infra("missing Chords reference");
  const names = ["held", "changing", "held_auto", "changing_auto", "total"];
  const limits: Record<string, number> = {};
  for (const name of names) {
    const percent = name === "total" ? 70 : 80;
    if (reference.improvement?.[name] !== percent)
      throw new Infra(`Chords reference has an invalid ${name} improvement`);
    const baseline = reference.limits[name];
    if (!Number.isSafeInteger(baseline) || baseline <= 0)
      throw new Infra(`Chords reference has an invalid ${name} limit`);
    limits[name] = Math.floor((baseline * percent) / 100);
  }
  const check = (counters: Record<string, number>, baseline = reference) =>
    compare(baseline, { ...reference, counters, output_bytes: 0 }, reference.inputs, reference.output_digest, 0);
  if (check(limits).length) throw new Infra("Chords rejected the largest allowed counts");
  for (const [name, limit] of Object.entries(limits)) {
    const excess = { ...limits, [name]: limit + 1 };
    const malformed = structuredClone(reference);
    Object.assign(malformed.limits, { [name]: "missing" });
    if (!hasExpected(check(excess, malformed), { field: `limits.${name}`, actual: "missing" }))
      throw new Infra(`Chords accepted a malformed ${name} budget`);
    const bypass = check(excess, { ...reference, reported: [name] });
    if (!hasExpected(bypass, { field: "reported", expected: "none", actual: name }))
      throw new Infra(`Chords accepted a report-only ${name} budget`);
    const failures = check(excess);
    if (failures.length !== 1 || !hasExpected(failures, { field: `counters.${name}`, expected: limit, actual: limit + 1 }))
      throw new Infra(`Chords ${name} failed its one-instruction control`);
    log("DIFF " + JSON.stringify(failures[0]));
  }
}

function checkSamplerMixLimits() {
  const { reference } = loadReference("07", "sampler-mix");
  if (!reference) throw new Infra("missing sampler mix reference");
  const check = (counters: Record<string, number>) =>
    compare(reference, { ...reference, counters, output_bytes: 0 }, reference.inputs, reference.output_digest, 0);
  const budgets: Record<string, { members: [string, string]; counterpart: [string, string] }> = {
    interpolation: {
      members: ["mono_interpolation", "stereo_interpolation"],
      counterpart: ["mono_mixing", "stereo_mixing"],
    },
    mixing: { members: ["mono_mixing", "stereo_mixing"], counterpart: ["mono_interpolation", "stereo_interpolation"] },
    mono: { members: ["mono_interpolation", "mono_mixing"], counterpart: ["stereo_interpolation", "stereo_mixing"] },
    stereo: { members: ["stereo_interpolation", "stereo_mixing"], counterpart: ["mono_interpolation", "mono_mixing"] },
  };
  const withSums = (parts: Record<string, number>): Record<string, number> => ({
    ...parts,
    interpolation: parts.mono_interpolation + parts.stereo_interpolation,
    mixing: parts.mono_mixing + parts.stereo_mixing,
    mono: parts.mono_interpolation + parts.mono_mixing,
    stereo: parts.stereo_interpolation + parts.stereo_mixing,
    total: parts.mono_interpolation + parts.mono_mixing + parts.stereo_interpolation + parts.stereo_mixing,
    edge_guard_reads: 0,
  });
  const requireBoundary = (name: string, percent: number, atLimit: Record<string, number>, grown: string) => {
    const limit = Math.floor((reference.limits[name] * percent) / 100);
    const passing = withSums(atLimit);
    if (passing[name] !== limit || check(passing).length)
      throw new Infra(`sampler mix rejected the largest allowed ${name} count`);
    const failures = check(withSums({ ...atLimit, [grown]: atLimit[grown] + 1 }));
    if (failures.length !== 1 || !hasExpected(failures, { field: `counters.${name}`, expected: limit, actual: limit + 1 }))
      throw new Infra(`sampler mix ${name} failed its one-instruction control`);
    log("DIFF " + JSON.stringify(failures[0]));
  };
  for (const [name, { members, counterpart }] of Object.entries(budgets)) {
    const limit = Math.floor((reference.limits[name] * 80) / 100);
    const first = Math.floor((reference.limits[members[0]] * 80) / 100);
    requireBoundary(name, 80, {
      [members[0]]: first,
      [members[1]]: limit - first,
      [counterpart[0]]: Math.floor(reference.limits[counterpart[0]] / 4),
      [counterpart[1]]: Math.floor(reference.limits[counterpart[1]] / 4),
    }, members[1]);
  }
  const totalLimit = Math.floor((reference.limits.total * 70) / 100);
  const share = (part: string) => Math.floor((reference.limits[part] * 70) / 100);
  requireBoundary("total", 70, {
    mono_interpolation: share("mono_interpolation"),
    mono_mixing: share("mono_mixing"),
    stereo_mixing: share("stereo_mixing"),
    stereo_interpolation: totalLimit - share("mono_interpolation") - share("mono_mixing") - share("stereo_mixing"),
  }, "stereo_interpolation");
}

function checkWorkerLimits() {
  const { reference } = loadReference("05", "worker-waits");
  if (!reference) throw new Infra("missing worker reference");
  const limit = Math.floor(reference.limits.total / 2);
  const { parks, failed_claims, wake_locks } = reference.limits;
  const notifications = limit - parks - failed_claims - wake_locks;
  const counters = { ...reference.limits, idle_polls: 0, total: limit, notifications };
  const check = (values: Record<string, number>, baseline = reference) =>
    compare(baseline, { ...reference, counters: values, output_bytes: 0 }, reference.inputs, reference.output_digest, 0);
  if (check(counters).length) throw new Infra("worker limit rejected");
  const failures = check({ ...counters, total: limit + 1, notifications: notifications + 1 });
  if (!hasExpected(failures, { field: "counters.total", expected: limit, actual: limit + 1 }))
    throw new Infra("worker limit accepted an excess operation");
  log("DIFF " + JSON.stringify(failures[0]));
  const zero = { ...reference, limits: { ...reference.limits, total: 0 } };
  if (!hasExpected(check(counters, zero), { field: "limits.total", actual: 0 }))
    throw new Infra("worker limit accepted an empty reference");
}

async function commandSelfcheck(cpus: string | null) {
  checkPadLimits();
  checkChordsLimits();
  checkWorkerLimits();
  checkSamplerMixLimits();
  prepare(cpus);
  const controls: Control[] = [
    {
      name: "excess-operation",
      rank: "00",
      caseId: "editor",
      inject: "excess-op",
      expected: (reference) => [
        {
          field: "counters.canvas_fills",
          expected: reference.limits.canvas_fills,
          actual: reference.limits.canvas_fills + 1,
        },
        {
          field: "counters.canvas_pixels",
          expected: reference.limits.canvas_pixels,
          actual: reference.limits.canvas_pixels + 1,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "altered-sample",
      rank: "00",
      caseId: "audio-kernel",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "lost-queue-event",
      rank: "00",
      caseId: "queue",
      inject: "lost-queue-event",
      expected: (reference) => [
        {
          field: "counters.queue_events_applied",
          expected: reference.limits.queue_events_applied,
          actual: reference.limits.queue_events_applied - 1,
        },
        { field: "counters.note_events", expected: reference.limits.note_events, actual: reference.limits.note_events - 2 },
        {
          field: "counters.engine_notes_started",
          expected: reference.limits.engine_notes_started,
          actual: reference.limits.engine_notes_started - 2,
        },
        {
          field: "counters.engine_voice_requests",
          expected: reference.limits.engine_voice_requests,
          actual: reference.limits.engine_voice_requests - 2,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "lost-trace-event",
      rank: "16",
      caseId: "render-trace",
      inject: "lost-trace-event",
      expected: (reference) => [
        {
          field: "counters.trace_events",
          expected: reference.limits.trace_events,
          actual: reference.limits.trace_events - 1,
        },
        {
          field: "counters.stage_setup_ticks",
          expected: reference.limits.stage_setup_ticks,
          actual: reference.limits.stage_setup_ticks - 5,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "lost-formatted-event",
      rank: "16",
      caseId: "render-trace",
      inject: "lost-formatted-event",
      expected: (reference) => [
        {
          field: "counters.trace_events_lost",
          expected: reference.limits.trace_events_lost,
          actual: reference.limits.trace_events_lost + 1,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "missing-fixture",
      rank: "00",
      caseId: "queue",
      overrides: { queue_tape: "tests/perf/fixtures/00/missing-queue-tape.txt" },
      expected: (reference) => [
        { field: "inputs.queue_tape", expected: reference.inputs.queue_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-trace-expected",
      rank: "16",
      caseId: "render-trace",
      overrides: { render_expected: "tests/perf/fixtures/16/missing-render-expected.txt" },
      expected: (reference) => [
        { field: "inputs.render_expected", expected: reference.inputs.render_expected, actual: "missing" },
      ],
    },
    {
      name: "submission-order",
      rank: "01",
      caseId: "dispatch",
      inject: "submission-order",
      expected: (reference) => [
        {
          field: "counters.imbalanced_ticks",
          expected: reference.limits.imbalanced_ticks,
          actual: 1100,
        },
        {
          field: "counters.imbalanced_batch_max_ticks",
          expected: reference.limits.imbalanced_batch_max_ticks,
          actual: 11,
        },
        {
          field: "counters.imbalanced_claims",
          expected: reference.limits.imbalanced_claims,
          actual: 400,
        },
        {
          field: "counters.demo_ticks",
          expected: reference.limits.demo_ticks,
          actual: 1399521,
        },
        {
          field: "counters.demo_batch_max_ticks",
          expected: reference.limits.demo_batch_max_ticks,
          actual: 3995,
        },
        {
          field: "counters.demo_claims",
          expected: reference.limits.demo_claims,
          actual: 8901,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "missing-demo-costs",
      rank: "01",
      caseId: "dispatch",
      overrides: { demo_costs: "tests/perf/fixtures/01/missing-demo-costs.txt" },
      expected: (reference) => [
        { field: "inputs.demo_costs", expected: reference.inputs.demo_costs, actual: "missing" },
      ],
    },
    {
      name: "altered-pluck-sample",
      rank: "02",
      caseId: "pluck",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "altered-master-sample",
      rank: "02",
      caseId: "pluck-master",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "missing-pluck-tape",
      rank: "02",
      caseId: "pluck",
      overrides: { pluck_tape: "tests/perf/fixtures/02/missing-pluck-tape.bin" },
      expected: (reference) => [
        { field: "inputs.pluck_tape", expected: reference.inputs.pluck_tape, actual: "missing" },
      ],
    },
    {
      name: "pluck-over-budget",
      rank: "02",
      caseId: "pluck",
      inject: "over-budget-instructions",
      expected: (reference) => [
        {
          field: "counters.guest_instructions",
          expected: Math.floor((reference.limits.guest_instructions * 95) / 100),
          actual: 753678115,
        },
      ],
    },
    {
      name: "pluck-scalar-over-limit",
      rank: "02",
      caseId: "pluck",
      inject: "over-limit-scalar-grids",
      expected: (reference) => [
        {
          field: "counters.pluck_scalar_grids",
          expected: reference.limits.pluck_scalar_grids,
          actual: 34005,
        },
      ],
    },
    {
      name: "pluck-post-merge-over",
      rank: "02",
      caseId: "pluck",
      inject: "post-merge-over-limit",
      expected: (reference) => {
        const check = reference.post_merge;
        if (!check) throw new Infra("pluck-post-merge-over: reference has no post_merge check");
        const baseline = check.baseline.guest_instructions;
        const percent = check.improvement.guest_instructions;
        return [
          {
            field: "counters.guest_instructions",
            expected: Math.floor((baseline * percent) / 100),
            actual: Math.floor((baseline * percent) / 100) + 1,
          },
        ];
      },
    },
    {
      name: "pluck-strict-scalar-over",
      rank: "02",
      caseId: "pluck",
      inject: "over-strict-scalar-grids",
      expected: (reference) => {
        const check = reference.post_merge;
        if (!check) throw new Infra("pluck-strict-scalar-over: reference has no post_merge check");
        const baseline = check.baseline.pluck_scalar_grids;
        const percent = check.improvement.pluck_scalar_grids;
        return [
          {
            field: "counters.pluck_scalar_grids",
            expected: Math.floor((baseline * percent) / 100),
            actual: Math.floor((baseline * percent) / 100) + 1,
          },
        ];
      },
    },
    {
      name: "missing-pluck-grid",
      rank: "02",
      caseId: "pluck",
      inject: "missing-grid",
      expected: (reference) => [
        {
          field: "case",
          expected: "a completed measurement",
          actual: `twill_perf: pluck: the guest rendered ${reference.limits.pluck_grids} grids, the host rendered ${reference.limits.pluck_grids - 1}`,
        },
      ],
    },
    {
      name: "missing-audio-equiv-tape",
      rank: "18",
      caseId: "audio-equivalence",
      overrides: { audio_equiv_tape: "tests/perf/fixtures/18/missing-equiv-tape.bin" },
      expected: (reference) => [
        { field: "inputs.audio_equiv_tape", expected: reference.inputs.audio_equiv_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-audio-equiv-expected",
      rank: "18",
      caseId: "audio-equivalence",
      overrides: { audio_equiv_expected: "tests/perf/fixtures/18/missing-equiv-expected.txt" },
      expected: (reference) => [
        { field: "inputs.audio_equiv_expected", expected: reference.inputs.audio_equiv_expected, actual: "missing" },
      ],
    },
    {
      name: "audio-equiv-flip-first",
      rank: "18",
      caseId: "audio-equivalence",
      inject: "flip-first",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual:
            "twill_perf: audio-equivalence: mismatch fixture=sampler-loop frame=0 channel=0 scalar=0x00000000 vector=0x00000001 differences=1",
        },
      ],
    },
    {
      name: "audio-equiv-flip-boundary",
      rank: "18",
      caseId: "audio-equivalence",
      inject: "flip-boundary",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual:
            "twill_perf: audio-equivalence: mismatch fixture=sampler-loop frame=4096 channel=1 scalar=0xbe96af0a vector=0xbe96af0b differences=1",
        },
      ],
    },
    {
      name: "audio-equiv-flip-final",
      rank: "18",
      caseId: "audio-equivalence",
      inject: "flip-final",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual:
            "twill_perf: audio-equivalence: mismatch fixture=sampler-loop frame=5119 channel=0 scalar=0x39fd766d vector=0x39fd766c differences=1",
        },
      ],
    },
    {
      name: "audio-equiv-altered-pluck",
      rank: "18",
      caseId: "audio-equivalence",
      inject: "altered-pluck",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual:
            "twill_perf: audio-equivalence: mismatch fixture=pluck frame=0 channel=0 scalar=0x00000000 vector=0x3a83126f differences=1",
        },
      ],
    },
    {
      name: "audio-equiv-vector-disabled",
      rank: "18",
      caseId: "audio-equivalence",
      inject: "vector-disabled",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual: "twill_perf: audio-equivalence: missing coverage fixture=pluck path=pluck_grouped actual=0",
        },
      ],
    },
    ...[
      ["altered-callback", "mismatch rate=48000 helpers=2 scene=rising-send callback=41"],
      ["altered-value", "difference 1.0e-02 rate=48000 helpers=2 scene=rising-send callback=41"],
      ["missing-callback", "short run rate=48000 helpers=2 scene=rising-send callbacks=41 of 42"],
      ["empty-run", "short run rate=48000 helpers=2 scene=steady callbacks=0 of 42"],
      ["serial-render", "wrong effect path rate=48000 helpers=2 scene=steady effect_dispatches=0"],
    ].map(([inject, message]): Control => ({
      name: `helper-lanes-${inject}`,
      rank: "18",
      caseId: "helper-lanes",
      inject,
      expected: () => [
        { field: "case", expected: "a completed measurement", actual: `twill_perf: helper-lanes: ${message}` },
      ],
    })),
    ...[
      ["click", "click change=timbre-saw note=24 held=400"],
      ["empty-run", "144 wakes expected, 0 ran"],
    ].map(([inject, message]): Control => ({
      name: `chord-wake-${inject}`,
      rank: "18",
      caseId: "chord-wake",
      inject,
      expected: () => [
        { field: "case", expected: "a completed measurement", actual: `twill_perf: chord-wake: ${message}` },
      ],
    })),
    ...[
      ["altered-sample", "peak error above the bound rate=48000 scene=virtual-analog"],
      ["scalar-twice", "no difference between the builds rate=24000 scene=reverb-clean"],
      ["empty-run", "missing scene rate=24000 build=vector scene=reverb-clean"],
    ].map(([inject, message]): Control => ({
      name: `kernel-bounds-${inject}`,
      rank: "18",
      caseId: "kernel-bounds",
      inject,
      expected: () => [
        { field: "case", expected: "a completed measurement", actual: `twill_perf: kernel-bounds: ${message}` },
      ],
    })),
    {
      name: "altered-song-sample",
      rank: "02",
      caseId: "pluck-song",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "altered-chords-sample",
      rank: "04",
      caseId: "chords",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "missing-chords-expected",
      rank: "04",
      caseId: "chords",
      overrides: { chords_expected: "tests/perf/fixtures/04/missing-chords-expected.txt" },
      expected: (reference) => [
        { field: "inputs.chords_expected", expected: reference.inputs.chords_expected, actual: "missing" },
      ],
    },
    {
      name: "missing-chords-tape",
      rank: "04",
      caseId: "chords",
      overrides: { chords_tape: "tests/perf/fixtures/04/missing-chords-tape.bin" },
      expected: (reference) => [
        { field: "inputs.chords_tape", expected: reference.inputs.chords_tape, actual: "missing" },
      ],
    },
    {
      name: "altered-chords-demo-sample",
      rank: "04",
      caseId: "chords-demo",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "missing-chords-demo-expected",
      rank: "04",
      caseId: "chords-demo",
      overrides: { chords_demo_expected: "tests/perf/fixtures/04/missing-chords-demo-expected.txt" },
      expected: (reference) => [
        { field: "inputs.chords_demo_expected", expected: reference.inputs.chords_demo_expected, actual: "missing" },
      ],
    },
    {
      name: "missing-pluck-song",
      rank: "02",
      caseId: "pluck-song",
      overrides: { pluck_song: "tests/perf/fixtures/02/missing-pluck-song.twill" },
      expected: (reference) => [
        { field: "inputs.pluck_song", expected: reference.inputs.pluck_song, actual: "missing" },
      ],
    },
    {
      name: "missing-pluck-song-expected",
      rank: "02",
      caseId: "pluck-song",
      overrides: { pluck_song_expected: "tests/perf/fixtures/02/missing-pluck-song-expected.txt" },
      expected: (reference) => [
        { field: "inputs.pluck_song_expected", expected: reference.inputs.pluck_song_expected, actual: "missing" },
      ],
    },
    {
      name: "missing-subdivision-tape",
      rank: "01",
      caseId: "subdivision",
      overrides: { subdivision_tape: "tests/perf/fixtures/01/missing-subdivision-tape.txt" },
      expected: (reference) => [
        { field: "inputs.subdivision_tape", expected: reference.inputs.subdivision_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-subdivision-expected",
      rank: "01",
      caseId: "subdivision",
      overrides: { subdivision_expected: "tests/perf/fixtures/01/missing-subdivision-expected.txt" },
      expected: (reference) => [
        { field: "inputs.subdivision_expected", expected: reference.inputs.subdivision_expected, actual: "missing" },
      ],
    },
    {
      name: "duplicate-subdivision-completion",
      rank: "01",
      caseId: "subdivision",
      inject: "duplicate-completion",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual: "twill_perf: subdivision: duplicate completion in ledger",
        },
      ],
    },
    {
      name: "omitted-subdivision-job",
      rank: "01",
      caseId: "subdivision",
      inject: "omitted-job",
      expected: () => [
        {
          field: "case",
          expected: "a completed measurement",
          actual: "twill_perf: subdivision: omitted job completion in ledger",
        },
      ],
    },
    {
      name: "altered-subdivision-sample",
      rank: "01",
      caseId: "subdivision",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "subdivision-over-ticks",
      rank: "01",
      caseId: "subdivision",
      inject: "over-tick",
      expected: (reference) =>
        ["dense3", "dense6", "dry3", "dry6"].map((key) => ({
          field: `counters.${key}_ticks`,
          expected: Math.floor((reference.limits[`${key}_ticks`] * 70) / 100),
          actual: Math.floor((reference.limits[`${key}_ticks`] * 70) / 100) + 1,
        })),
    },
    {
      name: "subdivision-over-idle",
      rank: "01",
      caseId: "subdivision",
      inject: "over-idle",
      expected: (reference) =>
        ["dense3", "dense6", "dry3", "dry6"].map((key) => ({
          field: `counters.${key}_idle`,
          expected: Math.floor((reference.limits[`${key}_idle`] * 50) / 100),
          actual: Math.floor((reference.limits[`${key}_idle`] * 50) / 100) + 1,
        })),
    },
    {
      name: "subdivision-over-sync",
      rank: "01",
      caseId: "subdivision",
      inject: "over-sync",
      expected: (reference) =>
        ["dense3", "dense6", "dry3", "dry6"].map((key) => ({
          field: `counters.${key}_sync`,
          expected: Math.floor((reference.limits[`${key}_sync`] * 50) / 100),
          actual: Math.floor((reference.limits[`${key}_sync`] * 50) / 100) + 1,
        })),
    },
    {
      name: "realtime-callback-allocation",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-alloc",
      expected: (reference) => [
        {
          field: "counters.direct_callback_allocations",
          expected: reference.limits.direct_callback_allocations,
          actual: reference.limits.direct_callback_allocations + 1,
        },
      ],
    },
    {
      name: "realtime-callback-free",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-free",
      expected: (reference) => [
        {
          field: "counters.direct_callback_frees",
          expected: reference.limits.direct_callback_frees,
          actual: reference.limits.direct_callback_frees + 1,
        },
      ],
    },
    {
      name: "realtime-callback-blocking-lock",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-lock",
      expected: (reference) => [
        {
          field: "counters.direct_callback_blocking_locks",
          expected: reference.limits.direct_callback_blocking_locks,
          actual: reference.limits.direct_callback_blocking_locks + 1,
        },
      ],
    },
    {
      name: "realtime-callback-blocking-wait",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-wait",
      expected: (reference) => [
        {
          field: "counters.direct_callback_blocking_waits",
          expected: reference.limits.direct_callback_blocking_waits,
          actual: reference.limits.direct_callback_blocking_waits + 1,
        },
      ],
    },
    {
      name: "realtime-callback-io",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-io",
      expected: (reference) => [
        {
          field: "counters.direct_callback_io",
          expected: reference.limits.direct_callback_io,
          actual: reference.limits.direct_callback_io + 1,
        },
      ],
    },
    {
      name: "realtime-callback-malloc",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-malloc",
      expected: (reference) => [
        {
          field: "counters.direct_callback_allocations",
          expected: reference.limits.direct_callback_allocations,
          actual: reference.limits.direct_callback_allocations + 1,
        },
      ],
    },
    {
      name: "realtime-callback-cfree",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-cfree",
      expected: (reference) => [
        {
          field: "counters.direct_callback_frees",
          expected: reference.limits.direct_callback_frees,
          actual: reference.limits.direct_callback_frees + 1,
        },
      ],
    },
    {
      name: "realtime-callback-calloc",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-calloc",
      expected: (reference) => [
        {
          field: "counters.direct_callback_allocations",
          expected: reference.limits.direct_callback_allocations,
          actual: reference.limits.direct_callback_allocations + 1,
        },
      ],
    },
    {
      name: "realtime-callback-realloc",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-realloc",
      expected: (reference) => [
        {
          field: "counters.direct_callback_allocations",
          expected: reference.limits.direct_callback_allocations,
          actual: reference.limits.direct_callback_allocations + 1,
        },
        {
          field: "counters.direct_callback_frees",
          expected: reference.limits.direct_callback_frees,
          actual: reference.limits.direct_callback_frees + 1,
        },
      ],
    },
    {
      name: "realtime-callback-cond-wait",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-cond-wait",
      expected: (reference) => [
        {
          field: "counters.direct_callback_blocking_locks",
          expected: reference.limits.direct_callback_blocking_locks,
          actual: reference.limits.direct_callback_blocking_locks + 1,
        },
        {
          field: "counters.direct_callback_blocking_waits",
          expected: reference.limits.direct_callback_blocking_waits,
          actual: reference.limits.direct_callback_blocking_waits + 1,
        },
      ],
    },
    {
      name: "realtime-safe-size-mismatch",
      rank: "17",
      caseId: "realtime-audio",
      inject: "control-size-mismatch",
      expected: (reference) => [
        {
          field: "counters.safe_callback_poll_failures",
          expected: reference.limits.safe_callback_poll_failures,
          actual: reference.limits.safe_callback_poll_failures + 1,
        },
        {
          field: "counters.safe_callback_size_mismatch_polls",
          expected: reference.limits.safe_callback_size_mismatch_polls,
          actual: reference.limits.safe_callback_size_mismatch_polls + 1,
        },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "missing-realtime-tape",
      rank: "17",
      caseId: "realtime-audio",
      overrides: { realtime_tape: "tests/perf/fixtures/17/missing-realtime-tape.txt" },
      expected: (reference) => [
        { field: "inputs.realtime_tape", expected: reference.inputs.realtime_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-realtime-expected",
      rank: "17",
      caseId: "realtime-audio",
      overrides: { realtime_expected: "tests/perf/fixtures/17/missing-realtime-expected.txt" },
      expected: (reference) => [
        { field: "inputs.realtime_expected", expected: reference.inputs.realtime_expected, actual: "missing" },
      ],
    },
    {
      name: "missing-steady-tape",
      rank: "06",
      caseId: "steady-voices",
      overrides: { steady_tape: "tests/perf/fixtures/06/missing-steady-voices.txt" },
      expected: (reference) => [
        { field: "inputs.steady_tape", expected: reference.inputs.steady_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-steady-expected",
      rank: "06",
      caseId: "steady-voices",
      overrides: { steady_expected: "tests/perf/fixtures/06/missing-steady-expected.txt" },
      expected: (reference) => [
        { field: "inputs.steady_expected", expected: reference.inputs.steady_expected, actual: "missing" },
      ],
    },
    {
      name: "altered-steady-sample",
      rank: "06",
      caseId: "steady-voices",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "steady-excess-evaluation",
      rank: "06",
      caseId: "steady-voices",
      inject: "excess-evaluation",
      expected: () => [{ field: "counters.constant_filter_evaluations", expected: 1, actual: 2 }],
    },
    {
      name: "altered-sampler-mix-sample",
      rank: "07",
      caseId: "sampler-mix",
      inject: "altered-sample",
      expected: (reference) => [{ field: "output_digest", expected: reference.output_digest, differs: true }],
    },
    {
      name: "sampler-mix-overread",
      rank: "07",
      caseId: "sampler-mix",
      inject: "overread",
      expected: (reference) => [
        { field: "counters.edge_guard_reads", expected: 0, differs: true },
        { field: "output_digest", expected: reference.output_digest, differs: true },
      ],
    },
    {
      name: "missing-sampler-mix-tape",
      rank: "07",
      caseId: "sampler-mix",
      overrides: { sampler_mix_tape: "tests/perf/fixtures/07/missing-sampler-mix-tape.bin" },
      expected: (reference) => [
        { field: "inputs.sampler_mix_tape", expected: reference.inputs.sampler_mix_tape, actual: "missing" },
      ],
    },
    {
      name: "missing-sampler-mix-expected",
      rank: "07",
      caseId: "sampler-mix",
      overrides: { sampler_mix_expected: "tests/perf/fixtures/07/missing-sampler-mix-expected.txt" },
      expected: (reference) => [
        { field: "inputs.sampler_mix_expected", expected: reference.inputs.sampler_mix_expected, actual: "missing" },
      ],
    },
  ];
  let rejected = 0;
  for (const control of controls) {
    const rankDef = findRank(control.rank);
    const caseDef = rankDef.cases.find((entry) => entry.id === control.caseId);
    if (!caseDef) throw new Infra(`selfcheck control ${control.name}: no case ${control.caseId}`);
    const reference = loadReference(control.rank, control.caseId);
    if (!reference.reference) throw new Infra(`selfcheck control ${control.name}: no reference`);
    const run = runCase(rankDef, caseDef, {
      resultsDir: `build/perf/selfcheck/${control.name}`,
      cpus,
      inject: control.inject,
      overrides: control.overrides,
    });
    const expected = control.expected(reference.reference);
    const matched = expected.every((entry) => hasExpected(run.failures, entry));
    const complete = run.failures.every((failure) => failure.expected !== undefined && failure.actual !== undefined);
    const expectedFields = [...new Set(expected.map((entry) => entry.field))].sort();
    const actualFields = [...new Set(run.failures.map((failure) => failure.field))].sort();
    const sameFields =
      expectedFields.length === actualFields.length && expectedFields.every((field, index) => field === actualFields[index]);
    if (!run.failures.length || !matched || !complete || !sameFields) {
      printFailures(run.failures);
      throw new Infra(`selfcheck ${control.name}: the checker accepted the control or reported an unexpected diff`);
    }
    log(`SELFCHECK ${control.name}: rejected (${run.failures.length} differences)`);
    for (const failure of run.failures) log("DIFF " + JSON.stringify(failure));
    rejected++;
  }
  const passControls: Control[] = [
    {
      name: "subdivision-at-limit",
      rank: "01",
      caseId: "subdivision",
      inject: "at-limit",
      expected: () => [],
    },
    {
      name: "pluck-post-merge-at-limit",
      rank: "02",
      caseId: "pluck",
      inject: "post-merge-at-limit",
      expected: () => [],
    },
  ];
  for (const control of passControls) {
    const rankDef = findRank(control.rank);
    const caseDef = rankDef.cases.find((entry) => entry.id === control.caseId);
    if (!caseDef) throw new Infra(`selfcheck control ${control.name}: no case ${control.caseId}`);
    const run = runCase(rankDef, caseDef, {
      resultsDir: `build/perf/selfcheck/${control.name}`,
      cpus,
      inject: control.inject,
    });
    if (run.failures.length) {
      printFailures(run.failures);
      throw new Infra(`selfcheck ${control.name}: the checker rejected the largest passing integer`);
    }
    log(`SELFCHECK ${control.name}: accepted`);
  }
  for (const rank of ["00", "01", "16", "02", "03", "04", "05", "06", "07", "17", "18"]) {
    const clean = runRanks(rank, `build/perf/selfcheck/clean-${rank}`, cpus);
    if (clean.failures.length) {
      printFailures(clean.failures);
      throw new CheckFailed();
    }
  }
  log(`selfcheck: ${rejected} controls rejected, clean reruns passed`);
}

function commandFreeze(rank: string, revision: string | null, cpus: string | null) {
  if (!revision) throw new Infra("freeze requires --revision <sha> so every reference records its provenance");
  if (!/^[0-9a-f]{40}$/i.test(revision)) throw new Infra("freeze requires a full 40-character revision");
  prepare(cpus, rank);
  const rankDef = findRank(rank);
  for (const caseDef of rankDef.cases) {
    const fixtures = fixtureHashes(caseDef, {});
    if (fixtures.missing.length) throw new Infra(`freeze ${rank}/${caseDef.id}: missing fixture ${fixtures.missing.join(", ")}`);
    const outputRelative = `build/perf/freeze/${rank}/${caseDef.id}.bin`;
    mkdirSync(dirname(hostPath(outputRelative)), { recursive: true });
    rmSync(hostPath(outputRelative), { force: true });
    const args = [
      containerPath(`${buildDir}/${caseDef.id === "worker-waits" ? "twill_workers" : "twill_perf"}`),
      caseDef.id,
      "--output",
      containerPath(outputRelative),
      ...caseArguments(caseDef, {}),
    ];
    const result = runDocker(args, { cpus, timeoutMs: caseTimeoutMs(caseDef), image: caseImage(caseDef) });
    if (result.status !== 0) throw new Infra(`freeze ${rank}/${caseDef.id}: ${result.stderr.trim() || `exit ${result.status}`}`);
    const measurement = JSON.parse(result.stdout.trim()) as Measurement;
    const output = readFileSync(hostPath(outputRelative));
    const reference: Reference = {
      schema: 1,
      rank,
      case: caseDef.id,
      seed: measurement.seed,
      units: sortedStrings(measurement.units),
      inputs: sortedStrings(mergeInputs(fixtures.inputs, measurement.inputs)),
      limits: sortedNumbers(measurement.counters),
      ...(caseDef.improvement ? { improvement: sortedNumbers(caseDef.improvement) } : {}),
      ...(caseDef.reported ? { reported: [...caseDef.reported].sort() } : {}),
      output_digest: "sha256:" + sha256(output),
      provenance: { revision, adapter, environment: environmentDigest() },
    };
    mkdirSync(dirname(referencePath(rank, caseDef.id)), { recursive: true });
    writeFileSync(referencePath(rank, caseDef.id), JSON.stringify(reference, null, 2) + "\n");
    log(`FREEZE ${rank}/${caseDef.id} ${reference.output_digest}`);
  }
}

function commandList() {
  readRegistry();
  for (const rankDef of registry.ranks) {
    for (const caseDef of rankDef.cases) log(`REGISTERED ${rankDef.rank} ${caseDef.id}: ${caseDef.description}`);
  }
  for (const entry of registry.pending) log(`PENDING ${entry.rank}${entry.issue ? ` (#${entry.issue})` : ""}`);
}

function usage(): never {
  log("usage: ./tools/perf <check|verify> <rank|all> [--cpus N]");
  log("       ./tools/perf selfcheck [--cpus N]");
  log("       ./tools/perf freeze <rank> --revision SHA [--cpus N]");
  log("       ./tools/perf list");
  process.exit(2);
}

async function main(args: string[]) {
  const positional: string[] = [];
  let cpus: string | null = null;
  let revision: string | null = null;
  for (let i = 0; i < args.length; ++i) {
    if (args[i] === "--cpus") {
      cpus = args[++i] ?? usage();
    } else if (args[i] === "--revision") {
      revision = args[++i] ?? usage();
    } else if (args[i].startsWith("-")) {
      usage();
    } else {
      positional.push(args[i]);
    }
  }
  const command = positional[0];
  if (!command) usage();
  readRegistry();
  if (command === "list") return commandList();
  if (command === "check") return commandCheck(positional[1] ?? usage(), cpus);
  if (command === "verify") return commandVerify(positional[1] ?? usage(), cpus);
  if (command === "selfcheck") return commandSelfcheck(cpus);
  if (command === "freeze") return commandFreeze(positional[1] ?? usage(), revision, cpus);
  usage();
}

main(process.argv.slice(2)).catch((error) => {
  if (error instanceof CheckFailed) {
    process.exitCode = 1;
    return;
  }
  if (error instanceof Infra) {
    process.stderr.write(`INFRA: ${error.message}\n`);
    process.exitCode = 2;
    return;
  }
  process.stderr.write(`INFRA: ${error instanceof Error ? error.stack ?? error.message : String(error)}\n`);
  process.exitCode = 2;
});
