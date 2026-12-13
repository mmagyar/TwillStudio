import { createDecipheriv, createHash, createHmac, getCiphers, randomBytes, timingSafeEqual } from "node:crypto";
import { createSocket } from "node:dgram";
import { closeSync, linkSync, mkdirSync, openSync, readFileSync, unlinkSync, writeFileSync } from "node:fs";
import { networkInterfaces } from "node:os";

const commands = new Map([
  ["play", "p"], ["stop", "s"], ["bench", "b"], ["four", "4"], ["low", "l"], ["safe", "a"],
  ["next", "+"], ["previous", "-"],
]);

const [file, action, arg] = process.argv.slice(2);
const interfaces = Object.values(networkInterfaces()).flat();
const addresses = interfaces.map(row => row?.address);
const privateIp = /^(10\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[01])\.)/;
if (action === "pair") {
  if (!arg || !addresses.includes(arg) || !privateIp.test(arg)) throw Error("Use a local private IPv4 address");
  const ip = Buffer.from(arg.split(".").map(Number));
  writeFileSync(file, Buffer.concat([ip, randomBytes(32)]), { flag: "wx", mode: 0o600 });
  process.exit(0);
}

const pairing = readFileSync(file);
const address = pairing.subarray(0, 4).join(".");
if (pairing.length !== 36 || !privateIp.test(address) || !addresses.includes(address))
  throw Error("Pairing requires a local private address");
const key = pairing.subarray(4);
const sign = (message: Buffer) => createHmac("sha256", key).update(message).digest();
const command = commands.get(action);
const release = action === "update" ? readFileSync(arg) : undefined;
if (release && (release.length < 4212 || release.length > 8388724 ||
    release.subarray(0, 12).toString() !== "TWLD00001-v1" || release.readUInt32LE(16) !== release.length - 116 ||
    !createHash("sha256").update(release.subarray(116)).digest().equals(release.subarray(20, 52))))
  throw Error("Invalid Twill Dev release");
let position = -1;
const collecting = action === "collect" || action === "follow";
if (collecting && (!arg || !getCiphers().includes("chacha20-poly1305")))
  throw Error("Use node tools/vita-dev.ts PAIR collect|follow OUTPUT_DIRECTORY with Node 24");
if (!command && !collecting && !release && action !== "watch")
  throw Error("Use update, collect, follow, watch, play, bench, four, stop, safe, low, next or previous");
const duration = action === "watch" ? Number(arg ?? 30) : release ? 45 : 10;
if (!Number.isInteger(duration) || duration < 1 || duration > 3600) throw Error("Invalid duration");
const net = interfaces.find(row => row?.address === address);
if (!net || net.internal) throw Error("Controller requires a LAN interface");
const mask = net.netmask.split(".").map(Number);
const local = address.split(".").map(Number);
const id = randomBytes(8);
let request = id;
let nonce: Buffer | undefined;
let sent = 0;
let last = 0;
const socket = createSocket("udp4");
let closed = false;
function finish(code: number) {
  closed = true;
  clearTimeout(timer);
  socket.close();
  process.exitCode = code;
}
const files = ["previous.log", "interrupted.log", "latest.psp2dmp"];
let session = "";
let index = 0;
let offset = 0;
let retries = 0;
let incomplete = false;
let output = Buffer.alloc(0);
let header = Buffer.alloc(0);
const timer = setTimeout(() => {
  if (release) {
    console.error("Update not confirmed", position);
    finish(1);
    return;
  }
  if (collecting) {
    console.error("No diagnostic progress. Leave Dev open and stop playback.");
    finish(1);
    return;
  }
  const fresh = last > 0 && performance.now() - last < 2000;
  if (!fresh || command) console.error("Timed out waiting for authenticated Vita response");
  finish(fresh && !command ? 0 : 1);
}, duration * 1000);
if (action === "follow") clearTimeout(timer);

function publish() {
  const digest = createHash("sha256").update(output).digest("hex");
  mkdirSync(arg, { recursive: true, mode: 0o700 });
  const path = arg + "/" + digest + "-" + files[index];
  const temp = arg + "/." + randomBytes(16).toString("hex");
  const fd = openSync(temp, "wx", 0o600);
  try {
    try {
      writeFileSync(fd, output);
    } finally {
      closeSync(fd);
    }
    try {
      linkSync(temp, path);
    } catch (error) {
      if (!(error instanceof Error && "code" in error && error.code === "EEXIST") ||
          !readFileSync(path).equals(output)) throw error;
    }
  } finally {
    unlinkSync(temp);
  }
  console.log("Saved", path, output.length);
}

function advance() {
  offset = retries = 0;
  output = Buffer.alloc(0);
  if (++index === files.length && action === "collect") finish(incomplete ? 1 : 0);
}

function diagnostic(packet: Buffer) {
  if (!nonce || packet.length < 67 || !packet.subarray(0, 30).equals(header) || performance.now() - sent >= 500) return;
  const cipher = createDecipheriv("chacha20-poly1305", sign(header), nonce.subarray(0, 12), { authTagLength: 16 });
  cipher.setAAD(header);
  cipher.setAuthTag(packet.subarray(-16));
  let data: Buffer;
  try {
    data = Buffer.concat([cipher.update(packet.subarray(30, -16)), cipher.final()]);
  } catch {
    return;
  }
  nonce = undefined;
  last = performance.now();
  const boot = data.subarray(0, 16).toString("hex");
  if (boot !== session) {
    session = boot;
    index = offset = retries = 0;
    incomplete = false;
    if (data[20]) console.error("Dev logging unavailable. Check storage and preserve log.txt.");
    output = Buffer.alloc(0);
    console.log("Connected", session);
    if (header[25] || header.readUInt32LE(26)) return;
  }
  if (header[25] === files.length) return;
  const size = data.readUInt32LE(16);
  if (size === 0xffffffff) {
    if (++retries < 3) return;
    console.error("Read failed", files[index]);
    incomplete = true;
    advance();
    return;
  }
  retries = 0;
  if (size > (index === 2 ? 32 * 1024 * 1024 : 256 * 1024) ||
      data.length !== 21 + Math.min(1024, size - offset) || (offset && output.length !== size))
    throw Error("Invalid diagnostic length");
  if (action === "collect") timer.refresh();
  if (!offset) output = Buffer.alloc(size);
  offset += data.copy(output, offset, 21);
  if (offset !== size) return;
  if (size) {
    try {
      publish();
    } catch (error) {
      console.error("Write failed", files[index], error);
      incomplete = true;
    }
  } else console.log("Unavailable", files[index]);
  advance();
}

socket.on("error", error => {
  if (closed) return;
  if (action === "follow" && "code" in error &&
      ["EAGAIN", "ENOBUFS", "ENETDOWN", "ENETUNREACH", "EHOSTUNREACH", "ECONNREFUSED"].includes(String(error.code))) {
    console.error("Waiting for network", error.message);
    return;
  }
  throw error;
});

socket.on("message", (packet, peer) => {
  if (closed || peer.port < 1 || packet.length < 49 || packet.length > (collecting ? 1091 : 768) || !privateIp.test(peer.address)) return;
  const ip = peer.address.split(".").map(Number);
  if (!mask.every((m, i) => ((ip[i] ^ local[i]) & m) === 0)) return;
  if (collecting && packet[0] === 68) {
    diagnostic(packet);
    return;
  }
  const body = packet.subarray(0, -32);
  if (!timingSafeEqual(sign(body), packet.subarray(-32))) return;
  if (body[0] === 84 && body.length === 17) {
    nonce = body.subarray(1);
    request = command ? id : randomBytes(8);
    sent = performance.now();
    if (collecting) {
      header = Buffer.concat([Buffer.from("D"), nonce, request, Buffer.alloc(5)]);
      header[25] = offset && sent - last > 2000 ? files.length : index;
      header.writeUInt32LE(header[25] === files.length ? 0 : offset, 26);
      const query = Buffer.from(header);
      query[0] = 71;
      socket.send(Buffer.concat([query, sign(query)]), peer.port, peer.address);
      return;
    }
    if (release && position >= 0 && position < release.length) {
      const cursor = Buffer.alloc(4);
      cursor.writeUInt32LE(position);
      const chunk = release.subarray(position, position ? position + 1200 : 116);
      const query = Buffer.concat([Buffer.from("U"), nonce, request, cursor, chunk]);
      socket.send(Buffer.concat([query, sign(query)]), peer.port, peer.address);
      return;
    }
    const reply = Buffer.concat([Buffer.from("C"), nonce, request, Buffer.from(command ?? "w")]);
    socket.send(Buffer.concat([reply, sign(reply)]), peer.port, peer.address);
    return;
  }
  if (body[0] !== 82 || body.length <= 26 || !nonce || !nonce.equals(body.subarray(1, 17)) ||
      !request.equals(body.subarray(17, 25)) || performance.now() - sent >= 500) return;
  nonce = undefined;
  last = performance.now();
  if (release) {
    const status = Object.fromEntries([...body.subarray(26).toString().matchAll(/([a-z]+)=(-?\d+)/g)]
      .map(m => [m[1], Number(m[2])]));
    if (status.build === release.readUInt32LE(12) && status.confirmed && status.build > 0) {
      console.log("Confirmed Dev build", status.build);
      finish(0);
      return;
    }
    if (!status.confirmed || status.build >= release.readUInt32LE(12) || status.play || status.bench ||
        !body[25] || (position >= 0 && status.update < 0)) {
      console.error("Update rejected", status.build, status.update);
      finish(2);
      return;
    }
    const next = position < 0 ? 0 : status.offset;
    if (next !== position) {
      if (next === release.length || next >> 18 !== position >> 18) console.log("Update bytes", next, release.length);
      timer.refresh();
      position = next;
    }
    return;
  }
  console.log(Date.now(), body.subarray(26).toString());
  if (!command) return;
  const accepted = body[25] === 1;
  if (!accepted && (action === "low" || action === "safe") && body.subarray(26).toString().includes("audio_ok=0"))
    console.error(action, "audio unavailable; check preferred_safe above and retry the buffer selection");
  else console.log(action, accepted ? "accepted" : "rejected");
  finish(accepted ? 0 : 2);
});
socket.bind(42836, address);
