import { SIZE, encode, decode, crc32 } from "./schema.js";
const ERRORS = [
  "OK",
  "Invalid packet",
  "Operation unavailable in this state",
  "Digest mismatch",
  "Flash I/O failed",
  "Wrong application image",
  "Wrong transfer offset",
  "Unexpected flash layout",
  "Journal conflict",
];
export const STATES = [
  "protected",
  "formatting",
  "owned",
  "restoring",
  "restored",
  "conflict",
];
export function deviceError(code, operation) {
  const error = Error(ERRORS[code] || `Device error ${code}`);
  return Object.assign(error, { code, operation });
}
export class ProfileClient {
  constructor() {
    this.transfers = Promise.resolve();
  }
  // Packet serialization alone does not protect begin/data/commit sequences.
  // Diagnostics may interleave; configuration transfers must run as a unit.
  transfer(run) {
    const result = this.transfers.then(run);
    this.transfers = result.catch(() => {});
    return result;
  }
  async info() {
    const data = await this.request(1);
    if (
      data.length !== 16 ||
      new TextDecoder().decode(data.slice(2)) !== "NAPE-MAINT/v1\0" ||
      data[0] >= STATES.length ||
      data[1] >= STATES.length
    )
      throw Error("Unexpected firmware family.");
    return { state: STATES[data[0]], bootState: STATES[data[1]] };
  }
  async status() {
    let d = await this.request(0x30);
    if (d.length !== 48 || d[0] !== 1)
      throw Error("This firmware does not support the profile editor.");
    if (
      new DataView(d.buffer, d.byteOffset, d.byteLength).getUint32(44, true) >=
      0x1000c
    ) {
      d = await this.request(0x30, 1);
      if (d.length !== 48 || !(d[35] & 0x80))
        throw Error("Invalid power status reply.");
    }
    const v = new DataView(d.buffer, d.byteOffset, d.byteLength);
    return {
      running: !!d[1],
      profile: d[2],
      buttons: d[3],
      sensor: d[4],
      radio: !!d[5],
      mode: d[6],
      usb: !!d[7],
      sensorResult: v.getInt32(8, true),
      samples: v.getUint32(12, true),
      errors: v.getUint32(16, true),
      dpi: v.getUint16(24, true),
      layers: d[26],
      recovery: !!d[27],
      power:
        d[35] & 0x80
          ? {
              percent: d[34] ? d[34] - 1 : null,
              source:
                d[35] & 2 ? "Charging" : d[35] & 1 ? "USB power" : "Battery",
            }
          : null,
      configVersion: d[42],
      previewActive: !!d[43],
      firmware: v.getUint32(44, true),
    };
  }
  async requireCurrent() {
    if (!currentFirmware(await this.status()))
      throw Error(
        "Update to the current firmware before editing settings (configuration v3 required). Nothing was written.",
      );
  }
  read(progress = () => {}) {
    return this.transfer(() => this.readConfiguration(progress));
  }
  async readConfiguration(progress) {
    await this.requireCurrent();
    let data = new Uint8Array(SIZE);
    for (let i = 0; i < SIZE; i += 48) {
      const n = Math.min(48, SIZE - i),
        chunk = await this.request(0x31, i, Uint8Array.of(n));
      if (chunk.length !== n) throw Error("Incomplete configuration read.");
      data.set(chunk, i);
      progress(Math.min(i + n, SIZE) / SIZE);
    }
    return decode(data);
  }
  upload(config, progress = () => {}, { preview = false, profile = 255 } = {}) {
    // Snapshot before queueing: later UI edits belong to a later transaction.
    const data = encode(config);
    return this.transfer(() =>
      this.uploadConfiguration(data, progress, preview, profile),
    );
  }
  async uploadConfiguration(data, progress, preview, profile) {
    await this.requireCurrent();
    const crc = new Uint8Array(preview ? 5 : 4);
    new DataView(crc.buffer).setUint32(0, crc32(data), true);
    if (preview) crc[4] = profile;
    await this.request(preview ? 0x36 : 0x32, SIZE, crc);
    for (let i = 0; i < SIZE; i += 48) {
      await this.request(0x33, i, data.slice(i, i + 48));
      progress((Math.min(i + 48, SIZE) / SIZE) * 0.65);
    }
    if (preview) {
      const reply = await this.request(0x37);
      if (
        reply.length !== 4 ||
        new DataView(reply.buffer, reply.byteOffset, 4).getUint32(0, true) !==
          crc32(data)
      )
        throw Error("Live preview verification failed.");
      progress(1);
      return;
    }
    await this.request(0x34);
    const readback = encode(
      await this.readConfiguration((p) => progress(0.65 + p * 0.35)),
    );
    if (readback.some((x, i) => x !== data[i]))
      throw Error(
        "Saved configuration readback differs. Read from device before making more changes.",
      );
  }
  resume() {
    return this.transfer(() => this.request(0x35));
  }
  discardPreview() {
    return this.transfer(async () => {
      await this.requireCurrent();
      await this.request(0x38);
    });
  }
}
export function currentFirmware(status) {
  return status?.configVersion === 3 && status.firmware >= 0x10009;
}
export function firmwareVersion(value) {
  return `${value >>> 16}.${(value >>> 8) & 255}.${value & 255}`;
}
