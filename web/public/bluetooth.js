import { ProfileClient, deviceError } from "./profile-client.js";

const uuid = (id) => `be07370${id}-5863-49ba-b89e-14998ae130bd`;
const delay = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

export class NapeBluetooth extends ProfileClient {
  static supported() {
    return !!navigator.bluetooth && globalThis.isSecureContext;
  }
  static choose() {
    return navigator.bluetooth.requestDevice({
      filters: [{ namePrefix: "Nape Pro BLE" }],
      optionalServices: [uuid(0)],
    });
  }
  constructor(device, { onDisconnect }) {
    super();
    this.device = device;
    this.onDisconnect = onDisconnect;
    this.queue = Promise.resolve();
    this.failed = false;
    this.notification = null;
    this.onReply = (event) => {
      const value = event.target.value;
      this.notification = new DataView(
        value.buffer.slice(
          value.byteOffset,
          value.byteOffset + value.byteLength,
        ),
      );
      this.wakeReply?.();
    };
    this.token = crypto.getRandomValues(new Uint32Array(1))[0] || 1;
    this.lost = () => {
      if (this.failed) return;
      this.failed = true;
      this.device.removeEventListener("gattserverdisconnected", this.lost);
      this.onDisconnect();
    };
  }
  async open() {
    const server = await this.device.gatt.connect();
    this.device.addEventListener("gattserverdisconnected", this.lost);
    let service;
    try {
      service = await server.getPrimaryService(uuid(0));
    } catch (e) {
      if (e.name !== "NotFoundError") throw e;
      throw Error(
        "This firmware has no Bluetooth editor service. Update the trackball over USB first.",
      );
    }
    this.command = await service.getCharacteristic(uuid(1));
    this.reply = await service.getCharacteristic(uuid(2));
    const capacity = await this.command.readValue();
    this.chunk = capacity.getUint8(0);
    this.notifications = capacity.byteLength > 1 && !!capacity.getUint8(1);
    if (this.notifications) {
      this.reply.addEventListener("characteristicvaluechanged", this.onReply);
      await this.reply.startNotifications();
    }
    if (this.chunk < 19 || this.chunk > 57)
      throw Error("Invalid Bluetooth editor protocol.");
  }
  async close() {
    this.failed = true;
    this.reply?.removeEventListener("characteristicvaluechanged", this.onReply);
    this.wakeReply?.();
    this.device.removeEventListener("gattserverdisconnected", this.lost);
    if (this.device.gatt.connected) this.device.gatt.disconnect();
  }
  request(op, offset = 0, data = new Uint8Array()) {
    const next = this.queue.then(async () => {
      if (this.failed)
        throw Error("Bluetooth disconnected. Reconnect to finish saving.");
      let timer;
      try {
        return await Promise.race([
          this.exchange(op, offset, data),
          new Promise((_, reject) => {
            timer = setTimeout(
              () => reject(Error("Bluetooth request timed out.")),
              12000,
            );
          }),
        ]);
      } catch (error) {
        if (!error.operation && !this.failed) {
          await this.close();
          this.onDisconnect();
        }
        throw error;
      } finally {
        clearTimeout(timer);
      }
    });
    this.queue = next.catch(() => {});
    return next;
  }
  async exchange(op, offset, data) {
    if (data.length > 48)
      throw Error("Configuration payload exceeds 48 bytes.");
    const frame = new Uint8Array(9 + data.length);
    const view = new DataView(frame.buffer);
    frame[0] = op;
    view.setUint32(1, this.token, true);
    view.setUint32(5, offset, true);
    frame.set(data, 9);
    this.notification = null;
    for (let pos = 0; pos < frame.length; pos += this.chunk) {
      if (this.failed) throw Error("Bluetooth disconnected.");
      const slice = frame.subarray(pos, pos + this.chunk);
      const part = new Uint8Array(1 + slice.length);
      part[0] = pos | (pos + slice.length === frame.length ? 0x80 : 0);
      part.set(slice, 1);
      await this.command.writeValueWithResponse(part);
    }
    while (!this.failed) {
      if (this.notifications && !this.notification) {
        await new Promise((resolve) => {
          const timer = setTimeout(resolve, 250);
          this.wakeReply = () => {
            clearTimeout(timer);
            resolve();
          };
        });
        this.wakeReply = null;
      }
      if (this.failed) throw Error("Bluetooth disconnected.");
      const reply = this.notification || (await this.reply.readValue());
      this.notification = null;
      if (!reply.byteLength) {
        await delay(12);
        continue;
      }
      if (
        reply.byteLength < 16 ||
        reply.getUint16(0) !== 0x4e50 ||
        reply.getUint8(2) !== 1 ||
        reply.getUint8(3) !== op ||
        reply.getUint32(4, true) !== this.token ||
        reply.getUint32(8, true) !== offset ||
        reply.getUint8(12) > 48 ||
        reply.byteLength !== 16 + reply.getUint8(12)
      )
        throw Error("Unexpected Bluetooth reply. Reconnect before editing.");
      if (reply.getUint8(13)) throw deviceError(reply.getUint8(13), op);
      return new Uint8Array(
        reply.buffer,
        reply.byteOffset + 16,
        reply.byteLength - 16,
      ).slice();
    }
    throw Error("Bluetooth disconnected.");
  }
}
