import test from "node:test";
import assert from "node:assert/strict";
import { AutoSave } from "../public/auto-save.js";
import { ProfileClient } from "../public/profile-client.js";
import { defaults, encode, crc32 } from "../public/schema.js";

const deferred = () => {
  let resolve, reject;
  const promise = new Promise((a, b) => {
    resolve = a;
    reject = b;
  });
  return { promise, resolve, reject };
};
test("an old apply cannot mark edits applied after stop/reconnect", async () => {
  const old = deferred();
  const save = new AutoSave({ apply: () => old.promise, delay: 100000 });
  save.edit();
  save.start();
  const pending = save.flush();
  save.stop();
  save.start();
  old.resolve();
  await pending;
  assert.equal(save.applied, 0);
  assert.equal(save.pending, true);
  save.stop();
});
test("an old failure cannot disable a reconnected autosave session", async () => {
  const old = deferred();
  let errors = 0;
  const save = new AutoSave({
    apply: () => old.promise,
    error: () => errors++,
    delay: 100000,
  });
  save.edit();
  save.start();
  const pending = save.flush();
  save.stop();
  save.start();
  old.reject(Error("old transport"));
  await pending;
  assert.equal(save.enabled, true);
  assert.equal(errors, 0);
  save.stop();
});
test("edits arriving during persistence remain unsaved", async () => {
  const write = deferred();
  const save = new AutoSave({
    save: () => write.promise,
    idle: 0,
    delay: 100000,
  });
  save.edit();
  save.start();
  save.applied = save.revision;
  const pending = save.flush();
  save.edit();
  write.resolve();
  await pending;
  assert.equal(save.saved, 1);
  assert.equal(save.revision, 2);
  assert.equal(save.pending, true);
  save.stop();
});

class Device extends ProfileClient {
  constructor() {
    super();
    this.saved = encode(defaults());
    this.events = [];
  }
  async requireCurrent() {}
  async request(op, offset = 0, data = new Uint8Array()) {
    await Promise.resolve(); // Allow a competing transfer to run between packets.
    this.events.push(op);
    if (op === 0x32 || op === 0x36) {
      assert.equal(this.staging, undefined, "overlapping begin");
      this.staging = new Uint8Array(offset);
    } else if (op === 0x33) this.staging.set(data, offset);
    else if (op === 0x34 || op === 0x37) {
      const reply = new Uint8Array(4);
      new DataView(reply.buffer).setUint32(0, crc32(this.staging), true);
      if (op === 0x34) this.saved = this.staging;
      this.staging = undefined;
      return reply;
    } else if (op === 0x31) return this.saved.slice(offset, offset + data[0]);
    return new Uint8Array();
  }
}
test("uploads serialize entire transactions and snapshot queued settings", async () => {
  const d = new Device(),
    a = defaults(),
    b = defaults();
  a.profiles[0].report_hz = 125;
  b.profiles[0].report_hz = 250;
  const expected = encode(b);
  const first = d.upload(a, () => {}, { preview: true });
  const second = d.upload(b);
  const read = d.read();
  b.profiles[0].report_hz = 1000;
  await Promise.all([first, second]);
  assert.deepEqual(encode(await read), expected);
  assert(d.events.indexOf(0x37) < d.events.indexOf(0x32));
});
test("a rejected transfer does not poison the next transaction", async () => {
  const d = new Device();
  const bad = d.transfer(() => {
    throw Error("rejected");
  });
  const next = d.read();
  await assert.rejects(bad, /rejected/);
  assert.deepEqual(encode(await next), encode(defaults()));
});
