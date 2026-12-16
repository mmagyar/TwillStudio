import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, readdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import { createConnection } from "node:net";
import { dirname, join, relative, resolve } from "node:path";

const HOST = "192.168.100.30";
const FTP_BASE = `ftp://${HOST}:1337/`;
const COMMAND_PORT = 1338;
const ORIGINAL_EBOOT_SHA256 = "1122660c5b7caf610537b9de5769ce4d3712746e7dd813d66eefbaee99ab535b";
const SONG_HASH = "da608401c403347a";
const EXPECTED = { model: "0x10000", arm: 333, bus: 222, gpu: 111, charging: 0, workers: 2, block: 1024 };

const args = new Map<string, string>();
for (let i = 2; i < process.argv.length; i += 2) args.set(process.argv[i], process.argv[i + 1]);
const baseVpk = resolve(args.get("--base") ?? "");
const candidateVpk = resolve(args.get("--candidate") ?? "");
const baseRevision = args.get("--base-revision");
const candidateRevision = args.get("--candidate-revision");
const label = args.get("--label") ?? "pluck-song";
const outDir = resolve(args.get("--out") ?? `.tmp/vita36/hardware-${label}`);
if (!args.get("--base") || !args.get("--candidate") || !baseRevision || !candidateRevision) {
  throw new Error("Usage: bun tools/vita-pluck-song-pairs.ts --base <vpk> --candidate <vpk> --base-revision <rev> --candidate-revision <rev> --label <label>");
}
if (!existsSync(baseVpk) || !existsSync(candidateVpk)) throw new Error("Missing VPK path");

const sha256 = (data: Uint8Array) => createHash("sha256").update(data).digest("hex");
const sleep = (ms: number) => new Promise(r => setTimeout(r, ms));

function curl(argv: string[], timeout: number) {
  const result = Bun.spawnSync(["curl", "--noproxy", "*", "-fsS", "--connect-timeout", "5", ...argv], {
    stdout: "pipe", stderr: "pipe", timeout,
  });
  if (result.exitCode !== 0) throw new Error(`curl failed (${result.exitCode}): ${Buffer.from(result.stderr).toString().trim()}`);
  return Buffer.from(result.stdout);
}
const ftpGet = (remote: string, maxTime = 120) => curl(["--max-time", String(maxTime), FTP_BASE + remote], (maxTime + 10) * 1000);
const ftpPut = (local: string, remote: string, maxTime = 120) => {
  curl(["--max-time", String(maxTime), "--ftp-create-dirs", "-T", local, FTP_BASE + remote], (maxTime + 10) * 1000);
};
function ftpList(remoteDir: string) {
  if (!remoteDir.endsWith("/")) remoteDir += "/";
  const listing = ftpGet(remoteDir, 30).toString("utf8");
  const entries: { kind: "d" | "f"; name: string }[] = [];
  for (const line of listing.split(/\r?\n/)) {
    const trimmed = line.trim();
    if (!trimmed) continue;
    const parts = trimmed.split(/\s+/);
    if (parts.length < 9) continue;
    const first = parts[0][0];
    if (first === "d" || first === "-") entries.push({ kind: first === "d" ? "d" : "f", name: parts.slice(8).join(" ") });
  }
  return entries;
}
function ftpDownloadTree(remoteDir: string, localDir: string, skipPackage = false) {
  mkdirSync(localDir, { recursive: true });
  for (const entry of ftpList(remoteDir)) {
    const remote = remoteDir.endsWith("/") ? remoteDir + entry.name : remoteDir + "/" + entry.name;
    const local = join(localDir, entry.name);
    if (entry.kind === "d") {
      if (!(skipPackage && /\/sce_sys\/?$/.test(remoteDir) && entry.name === "package")) ftpDownloadTree(remote, local, skipPackage);
    } else {
      const bytes = ftpGet(remote);
      mkdirSync(dirname(local), { recursive: true });
      writeFileSync(local, bytes);
    }
  }
}
function ftpUploadTree(localDir: string, remoteDir: string) {
  for (const name of readdirSync(localDir).sort()) {
    const local = join(localDir, name);
    const remote = remoteDir.replace(/\/$/, "") + "/" + relative(localDir, local).replaceAll("\\", "/");
    if (statSync(local).isDirectory()) ftpUploadTree(local, remote);
    else ftpPut(local, remote);
  }
}
function command(cmd: string, timeoutMs = 60000) {
  return new Promise<string>((resolvePromise, reject) => {
    const socket = createConnection({ host: HOST, port: COMMAND_PORT });
    let data = "";
    const timer = setTimeout(() => { socket.destroy(); reject(new Error(`timeout command: ${cmd.trim()}`)); }, timeoutMs);
    socket.setEncoding("utf8");
    socket.on("connect", () => socket.write(cmd.endsWith("\n") ? cmd : cmd + "\n"));
    socket.on("data", chunk => { data += chunk; if (data.includes("\n")) { clearTimeout(timer); socket.destroy(); resolvePromise(data.trim()); } });
    socket.on("close", () => { if (data.trim()) { clearTimeout(timer); resolvePromise(data.trim()); } });
    socket.on("error", error => { clearTimeout(timer); reject(error); });
  });
}
async function ensureExited() {
  const deadline = Date.now() + 20000;
  while (Date.now() < deadline) {
    const response = await command("quit TWIL00001", 10000);
    if (response.startsWith("Error")) return;
    if (response !== "Quit.") throw new Error(`unexpected quit response: ${response}`);
    await sleep(500);
  }
  throw new Error("TwillStudio did not exit");
}
async function deploy(localDir: string, name: string) {
  const remoteStage = `ux0:/data/vita36-hw-deploy/${name}`;
  ftpUploadTree(localDir, remoteStage);
  const staged = ftpGet(`${remoteStage}/eboot.bin`);
  if (sha256(staged) !== sha256(readFileSync(join(localDir, "eboot.bin")))) throw new Error(`${name}: staged eboot verification failed`);
  const promoted = await command(`promote ${remoteStage}`, 120000);
  if (promoted !== "Promoted.") throw new Error(`${name}: promote failed: ${promoted}`);
}
async function restoreOriginal(originalDir: string, originalHash: string) {
  await deploy(originalDir, "original");
  const restored = ftpGet("ux0:/app/TWIL00001/eboot.bin");
  if (sha256(restored) !== originalHash) throw new Error("restored original eboot hash mismatch");
}
function unzipVpk(vpk: string, dest: string) {
  rmSync(dest, { recursive: true, force: true });
  mkdirSync(dest, { recursive: true });
  const unzip = Bun.spawnSync(["unzip", "-q", "-o", vpk, "-d", dest], { stdout: "pipe", stderr: "pipe" });
  if (unzip.exitCode !== 0) throw new Error(`unzip failed: ${Buffer.from(unzip.stderr).toString()}`);
}

const runRoot = join(outDir, "runs");
const stageRoot = join(outDir, "stage");
rmSync(outDir, { recursive: true, force: true });
mkdirSync(runRoot, { recursive: true });
mkdirSync(stageRoot, { recursive: true });
const originalDir = join(stageRoot, "original");
const baseStage = join(stageRoot, "base");
const candidateStage = join(stageRoot, "candidate");

type Launch = {
  session: number; kind: "warmup" | "pair"; pair: number | null; first: string; build: string;
  total_us: number; hash: string; device: Record<string, string | number>; log: string; vpk: string;
};
type Sample = { session: number; pair: number; first: string; order: string[]; total_us: number; hash: string; device: Record<string, string | number>; log: string };
const launches: Launch[] = [];
let originalHash = "";

async function runLaunch(session: number, kind: "warmup" | "pair", pair: number | null, first: string, build: string) {
  const name = `${label}-s${session}-${kind === "warmup" ? "warmup" : `p${pair}`}-${build}`;
  const vpk = build === "base" ? baseVpk : candidateVpk;
  const stage = build === "base" ? baseStage : candidateStage;
  await ensureExited();
  try {
    const empty = join(runRoot, `${name}.empty`);
    writeFileSync(empty, "");
    ftpPut(empty, "ux0:/data/TwillStudio/log.txt");
    await deploy(stage, name);
    let launched = "";
    for (let i = 0; i < 30; ++i) {
      launched = await command("launch TWIL00001", 60000);
      if (launched === "Launched.") break;
      await sleep(500);
    }
    if (launched !== "Launched.") throw new Error(`launch failed: ${launched}`);
    let text = "";
    let lastSize = 0;
    let lastGrowth = Date.now();
    const deadline = Date.now() + 300000;
    while (Date.now() < deadline) {
      text = ftpGet("ux0:/data/TwillStudio/log.txt").toString("utf8");
      if (text.includes("bench done")) break;
      if (text.length !== lastSize) { lastSize = text.length; lastGrowth = Date.now(); }
      if (Date.now() - lastGrowth > 30000) throw new Error(`benchmark output stopped growing\n${text.slice(-1000)}`);
      await sleep(500);
    }
    const logPath = join(runRoot, `${name}.log`);
    writeFileSync(logPath, text);
    if (!text.includes("bench done")) throw new Error(`benchmark timeout for ${name}`);
    const deviceMatch = text.match(/^bench device model (\S+) arm_mhz (\d+) bus_mhz (\d+) gpu_mhz (\d+) charging (\d+) battery (\d+) workers (\d+) block (\d+)$/m);
    if (!deviceMatch) throw new Error(`missing device settings in ${logPath}`);
    const device = {
      model: deviceMatch[1], arm_mhz: Number(deviceMatch[2]), bus_mhz: Number(deviceMatch[3]),
      gpu_mhz: Number(deviceMatch[4]), charging: Number(deviceMatch[5]), battery: Number(deviceMatch[6]),
      workers: Number(deviceMatch[7]), block: Number(deviceMatch[8]),
    };
    if (device.model !== EXPECTED.model || device.arm_mhz !== EXPECTED.arm || device.bus_mhz !== EXPECTED.bus ||
        device.gpu_mhz !== EXPECTED.gpu || device.charging !== EXPECTED.charging ||
        device.workers !== EXPECTED.workers || device.block !== EXPECTED.block) {
      throw new Error(`unexpected device settings in ${logPath}: ${JSON.stringify(device)}`);
    }
    const songLines = [...text.matchAll(/^bench pluck-song total_us (\d+) hash ([0-9a-f]{16}) tracks (\d+) nonzero (\d+)$/gm)];
    if (songLines.length !== 1) throw new Error(`expected one all-Pluck result in ${logPath}, got ${songLines.length}`);
    const [, totalText, hash, tracks, nonzero] = songLines[0];
    if (hash !== SONG_HASH || tracks !== "6" || nonzero !== "6") {
      throw new Error(`unexpected all-Pluck result in ${logPath}: ${songLines[0][0]}`);
    }
    const launch: Launch = { session, kind, pair, first, build, total_us: Number(totalText), hash, device, log: logPath, vpk };
    launches.push(launch);
    console.log(`${name} total_us ${launch.total_us} hash ${hash}`);
    return launch;
  } finally {
    await ensureExited();
    if (originalHash) await restoreOriginal(originalDir, originalHash);
  }
}

ftpDownloadTree("ux0:/app/TWIL00001", originalDir, true);
originalHash = sha256(readFileSync(join(originalDir, "eboot.bin")));
if (originalHash !== ORIGINAL_EBOOT_SHA256) throw new Error(`installed original eboot hash mismatch: ${originalHash}`);
unzipVpk(baseVpk, baseStage);
unzipVpk(candidateVpk, candidateStage);
const baseVpkHash = sha256(readFileSync(baseVpk));
const candidateVpkHash = sha256(readFileSync(candidateVpk));

const sessions = [
  { session: 1, warmup: ["base", "candidate"] },
  { session: 2, warmup: ["candidate", "base"] },
];
const pairs: { session: number; pair: number; first: string; base: Launch; candidate: Launch }[] = [];
for (const { session, warmup } of sessions) {
  for (const build of warmup) await runLaunch(session, "warmup", null, warmup[0], build);
  for (let p = 0; p < 5; ++p) {
    const first = (session === 1 ? (p % 2 === 0 ? "base" : "candidate") : (p % 2 === 0 ? "candidate" : "base"));
    const second = first === "base" ? "candidate" : "base";
    const firstLaunch = await runLaunch(session, "pair", p, first, first);
    const secondLaunch = await runLaunch(session, "pair", p, first, second);
    const base = first === "base" ? firstLaunch : secondLaunch;
    const candidate = first === "base" ? secondLaunch : firstLaunch;
    pairs.push({ session, pair: p, first, base, candidate });
  }
}
const median = (values: number[]) => {
  const sorted = [...values].sort((a, b) => a - b);
  const mid = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
};
const baseSamples = pairs.map(x => x.base.total_us);
const candidateSamples = pairs.map(x => x.candidate.total_us);
const pairRatios = pairs.map(x => x.candidate.total_us / x.base.total_us);
const baseMedian = median(baseSamples);
const candidateMedian = median(candidateSamples);
const ratio = candidateMedian / baseMedian;
const medianPairedRatio = median(pairRatios);
const sessionSummaries = [1, 2].map(session => {
  const sessionPairs = pairs.filter(x => x.session === session);
  const sessionRatios = sessionPairs.map(x => x.candidate.total_us / x.base.total_us);
  const sessionBaseMedian = median(sessionPairs.map(x => x.base.total_us));
  const sessionCandidateMedian = median(sessionPairs.map(x => x.candidate.total_us));
  return {
    session,
    pairCount: sessionPairs.length,
    baseMedian: sessionBaseMedian,
    candidateMedian: sessionCandidateMedian,
    medianPairedRatio: median(sessionRatios),
    ratioOfMedians: sessionCandidateMedian / sessionBaseMedian,
    requirement: median(sessionRatios) <= 0.70,
  };
});
const requirement = sessionSummaries.every(x => x.requirement) && medianPairedRatio <= 0.70;
const summary = {
  label, baseRevision, candidateRevision, baseVpk, candidateVpk, baseVpkHash, candidateVpkHash,
  songHash: SONG_HASH, originalEbootSha256: originalHash,
  warmups: launches.filter(x => x.kind === "warmup"),
  pairs: pairs.map(x => ({
    session: x.session, pair: x.pair, first: x.first,
    base_us: x.base.total_us, candidate_us: x.candidate.total_us,
    base_hash: x.base.hash, candidate_hash: x.candidate.hash,
    ratio: x.candidate.total_us / x.base.total_us,
  })),
  tenPairs: pairs.length,
  baseMedian, candidateMedian, ratio, medianPairedRatio,
  sessionSummaries,
  requirement,
  deviceSettings: pairs.map(x => ({ session: x.session, pair: x.pair, base: x.base.device, candidate: x.candidate.device })),
  logs: launches.map(x => x.log),
};
writeFileSync(join(outDir, "summary.json"), JSON.stringify(summary, null, 2) + "\n");
console.log(JSON.stringify({ label, baseRevision, candidateRevision, baseVpkHash, candidateVpkHash, baseMedian, candidateMedian, ratio, medianPairedRatio, sessionSummaries, requirement, summary: join(outDir, "summary.json") }, null, 2));
if (!requirement) throw new Error(`candidate/base median paired ratio exceeds 0.70: ${JSON.stringify(sessionSummaries)}`);
