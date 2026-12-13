import { createHash, generateKeyPairSync, sign } from "node:crypto";
import { readFileSync, writeFileSync } from "node:fs";

const [file, input, number, destination] = process.argv.slice(2);
if (input === "init") {
  const keys = generateKeyPairSync("ed25519");
  writeFileSync(file, keys.privateKey.export({ type: "pkcs8", format: "pem" }), { mode: 0o600, flag: "wx" });
  writeFileSync(file + ".pub", keys.publicKey.export({ type: "spki", format: "der" }).subarray(-32), { flag: "wx" });
} else {
  const version = Number(number);
  const bytes = readFileSync(input);
  if (!Number.isSafeInteger(version) || version < 1 || version > 0x7fffffff ||
      bytes.length < 4096 || bytes.length > 8 * 1024 * 1024 || bytes.readUInt32LE() !== 0x454353)
    throw Error("Expected a versioned Twill Dev SELF");
  const header = Buffer.alloc(20);
  header.write("TWLD00001-v1");
  header.writeUInt32LE(version, 12);
  header.writeUInt32LE(bytes.length, 16);
  const manifest = Buffer.concat([header, createHash("sha256").update(bytes).digest()]);
  const signature = sign(null, manifest, readFileSync(file));
  writeFileSync(destination, Buffer.concat([manifest, signature, bytes]), { flag: "wx" });
}
