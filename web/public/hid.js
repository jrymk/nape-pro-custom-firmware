import { ProfileClient, deviceError } from "./profile-client.js";
export { STATES, currentFirmware, firmwareVersion } from "./profile-client.js";
export class NapeHID extends ProfileClient {
  constructor(device, { timeout = 12000, onDisconnect = () => {} } = {}) {
    super();
    this.device = device;
    this.timeout = timeout;
    this.onDisconnect = onDisconnect;
    this.token = crypto.getRandomValues(new Uint32Array(1))[0] || 1;
    this.queue = Promise.resolve();
    this.pending = null;
    this.failed = false;
    this.report = (e) => this.receive(e);
    this.disconnected = (e) => {
      if (e.device === device) {
        this.fail(
          Error("Trackball disconnected. Unsaved changes are retained."),
        );
        onDisconnect();
      }
    };
  }
  static supported() {
    return !!globalThis.navigator?.hid && globalThis.isSecureContext;
  }
  static matches(device) {
    return (
      device.vendorId === 0x3434 &&
      device.productId === 0x0440 &&
      device.collections?.some((c) => c.usagePage === 0xff5d && c.usage === 1)
    );
  }
  static async authorized() {
    if (!this.supported()) return [];
    return (await navigator.hid.getDevices()).filter((d) => this.matches(d));
  }
  static async choose() {
    if (!this.supported())
      throw Error(
        "WebHID needs desktop Chrome or Edge on HTTPS or localhost. You can still view and export profiles offline.",
      );
    const devices = await navigator.hid.requestDevice({
      filters: [
        { vendorId: 0x3434, productId: 0x0440, usagePage: 0xff5d, usage: 1 },
      ],
    });
    if (!devices.length)
      throw Error(
        "No device selected. Connect the trackball’s own USB cable and use custom firmware.",
      );
    return devices[0];
  }
  async open() {
    if (
      !this.device.collections?.some(
        (c) => c.usagePage === 0xff5d && c.usage === 1,
      )
    )
      throw Error("Select the custom maintenance interface.");
    if (!this.device.opened) await this.device.open();
    this.device.addEventListener("inputreport", this.report);
    globalThis.navigator?.hid?.addEventListener(
      "disconnect",
      this.disconnected,
    );
  }
  fail(error) {
    this.failed = true;
    if (this.pending) {
      const p = this.pending;
      this.pending = null;
      clearTimeout(p.timer);
      p.reject(error);
    }
  }
  async close() {
    this.fail(Error("USB connection closed."));
    this.device.removeEventListener("inputreport", this.report);
    globalThis.navigator?.hid?.removeEventListener(
      "disconnect",
      this.disconnected,
    );
    if (this.device.opened) await this.device.close();
  }
  receive(event) {
    if (!this.pending || event.reportId !== 0) return;
    const data = new Uint8Array(
        event.data.buffer,
        event.data.byteOffset,
        event.data.byteLength,
      ),
      p = this.pending;
    if (data.length !== 64) {
      this.fail(Error("Malformed USB response. Reconnect before retrying."));
      return;
    }
    if (p.frame.slice(0, 12).some((x, i) => x !== data[i])) return; // Ignore an unrelated report; never accept a stale operation.
    clearTimeout(p.timer);
    this.pending = null;
    if (data[12] > 48) {
      this.failed = true;
      p.reject(Error("Malformed response length. Reconnect."));
      return;
    }
    if (data[13]) {
      p.reject(deviceError(data[13], p.frame[3]));
      return;
    }
    p.resolve(data.slice(16, 16 + data[12]));
  }
  sendFrame(frame) {
    return this.device.sendReport(0, frame);
  }
  request(op, offset = 0, data = new Uint8Array()) {
    const task = () => {
      if (this.failed || !this.device.opened)
        throw Error("USB session unavailable. Reconnect before retrying.");
      if (data.length > 48) throw Error("USB payload exceeds 48 bytes.");
      const frame = new Uint8Array(64),
        v = new DataView(frame.buffer);
      frame.set([78, 80, 1, op]);
      v.setUint32(4, this.token, true);
      v.setUint32(8, offset, true);
      frame[12] = data.length;
      frame.set(data, 16);
      return new Promise((resolve, reject) => {
        this.pending = {
          frame,
          resolve,
          reject,
          timer: setTimeout(
            () =>
              this.fail(
                Error(
                  "USB request timed out. Reconnect; use the local utility’s config-resume if input is paused.",
                ),
              ),
            this.timeout,
          ),
        };
        // WebHID takes the report ID separately (unlike hidapi's leading zero).
        Promise.resolve()
          .then(() => this.sendFrame(frame))
          .catch((e) => this.fail(Error(`USB write failed: ${e.message}`)));
      });
    };
    const result = this.queue.then(task);
    this.queue = result.catch(() => {});
    return result;
  }
}
