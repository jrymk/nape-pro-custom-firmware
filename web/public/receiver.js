import { NapeHID } from "./hid.js";
// Stock Link-KM raw-HID tunnel. Firmware updates remain USB-only.
export class NapeReceiver extends NapeHID {
  static matches(d) {
    return (
      d.vendorId === 0x3434 &&
      d.productId === 0xd026 &&
      d.collections?.some((c) => c.usagePage === 0xff60 && c.usage === 0x61)
    );
  }
  static async choose() {
    if (!this.supported())
      throw Error("Receiver configuration needs desktop Chrome or Edge.");
    const [d] = await navigator.hid.requestDevice({
      filters: [
        { vendorId: 0x3434, productId: 0xd026, usagePage: 0xff60, usage: 0x61 },
      ],
    });
    if (!d) throw Error("No receiver selected.");
    return d;
  }
  async open() {
    if (!NapeReceiver.matches(this.device))
      throw Error("Select the Keychron Link-KM receiver.");
    if (!this.device.opened) await this.device.open();
    const c = this.device.collections.find(
      (c) => c.usagePage === 0xff60 && c.usage === 0x61,
    );
    this.outputId = c.outputReports?.[0]?.reportId ?? 0;
    this.inputId = c.inputReports?.[0]?.reportId ?? 0;
    this.tag = crypto.getRandomValues(new Uint16Array(1))[0];
    this.device.addEventListener("inputreport", this.report);
    navigator.hid.addEventListener("disconnect", this.disconnected);
  }
  async sendFrame(frame) {
    this.tag = (this.tag + 1) & 65535;
    this.fragments = 0;
    this.response = new Uint8Array(64);
    const tag = this.tag;
    clearTimeout(this.retry);
    const send = async () => {
      for (let i = 0; i < 3 && this.pending && tag === this.tag; i++) {
        const f = new Uint8Array(32);
        f.set([0x7e, 78, 80, 1, tag & 255, tag >> 8, i, 3]);
        f.set(frame.slice(i * 24, Math.min(64, (i + 1) * 24)), 8);
        await this.device.sendReport(this.outputId, f);
        // The stock receiver has a small downlink queue. Pace fragments.
        await new Promise((resolve) => setTimeout(resolve, 20));
      }
      if (this.pending && tag === this.tag) {
        this.retry = setTimeout(
          () =>
            send().catch((e) => {
              if (tag === this.tag) this.fail(e);
            }),
          700,
        );
      }
    };
    await send();
  }

  receive(e) {
    if (!this.pending || e.reportId !== this.inputId) return;
    const f = new Uint8Array(
      e.data.buffer,
      e.data.byteOffset,
      e.data.byteLength,
    );
    if (
      f.length !== 32 ||
      f[0] !== 0x7e ||
      f[1] !== 78 ||
      f[2] !== 80 ||
      f[3] !== 1 ||
      (f[4] | (f[5] << 8)) !== this.tag ||
      f[6] > 2 ||
      f[7] !== 3
    )
      return;
    const i = f[6];
    this.response.set(f.slice(8, 8 + Math.min(24, 64 - i * 24)), i * 24);
    this.fragments |= 1 << i;
    if (this.fragments === 7) {
      super.receive({ reportId: 0, data: new DataView(this.response.buffer) });
      if (!this.pending) clearTimeout(this.retry);
    }
  }
  fail(error) {
    clearTimeout(this.retry);
    super.fail(error);
  }
}
