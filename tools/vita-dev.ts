import { createHmac, randomBytes, timingSafeEqual } from "node:crypto";
import { createSocket } from "node:dgram";
import { readFileSync, writeFileSync } from "node:fs";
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
if (!command && action !== "watch") throw Error("Use watch, play, bench, four, stop, safe, low, next or previous");
const duration = action === "watch" ? Number(arg ?? 30) : 10;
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
const timer = setTimeout(() => {
  const fresh = last > 0 && performance.now() - last < 2000;
  if (!fresh || command) console.error("Timed out waiting for authenticated Vita response");
  finish(fresh && !command ? 0 : 1);
}, duration * 1000);

socket.on("message", (packet, peer) => {
  if (closed || peer.port < 1 || packet.length < 49 || packet.length > 512 || !privateIp.test(peer.address)) return;
  const ip = peer.address.split(".").map(Number);
  if (!mask.every((m, i) => ((ip[i] ^ local[i]) & m) === 0)) return;
  const body = packet.subarray(0, -32);
  if (!timingSafeEqual(sign(body), packet.subarray(-32))) return;
  if (body[0] === 84 && body.length === 17) {
    nonce = body.subarray(1);
    request = command ? id : randomBytes(8);
    sent = performance.now();
    const reply = Buffer.concat([Buffer.from("C"), nonce, request, Buffer.from(command ?? "w")]);
    socket.send(Buffer.concat([reply, sign(reply)]), peer.port, peer.address);
    return;
  }
  if (body[0] !== 82 || body.length <= 26 || !nonce || !nonce.equals(body.subarray(1, 17)) ||
      !request.equals(body.subarray(17, 25)) || performance.now() - sent >= 500) return;
  nonce = undefined;
  last = performance.now();
  console.log(Date.now(), body.subarray(26).toString());
  if (!command) return;
  const accepted = body[25] === 1;
  if (!accepted && (action === "low" || action === "safe") && body.subarray(26).toString().includes("audio_ok=0"))
    console.error(action, "audio unavailable; check preferred_safe above and retry the buffer selection");
  else console.log(action, accepted ? "accepted" : "rejected");
  finish(accepted ? 0 : 2);
});
socket.bind(42836, address);
