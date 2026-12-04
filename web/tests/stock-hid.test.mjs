import test from "node:test";
import assert from "node:assert/strict";
import { StockHID } from "../public/maintenance.js";

test("closing the stock updater rejects its request and removes listeners", async () => {
  const bus = new EventTarget();
  const previous = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: { hid: bus },
  });
  const device = new EventTarget();
  device.opened = false;
  device.open = async () => {
    device.opened = true;
  };
  device.close = async () => {
    device.opened = false;
  };
  device.sendReport = async () => {};
  const client = new StockHID(device);
  try {
    await client.open();
    const request = assert.rejects(client.command(0x60), /closed/);
    await client.close();
    await request;
    assert.equal(client.pending, null);
    await assert.rejects(client.command(0x60), /not connected/);

    await client.open();
    const disconnected = assert.rejects(client.command(0x60), /disconnected/);
    const event = new Event("disconnect");
    event.device = device;
    bus.dispatchEvent(event);
    await disconnected;
    assert.equal(client.pending, null);
  } finally {
    await client.close();
    if (previous) Object.defineProperty(globalThis, "navigator", previous);
    else delete globalThis.navigator;
  }
});
