import assert from "node:assert/strict";
import {
    bindDragSource, bindDropTarget, createTransferImports, createWebTransfer,
    decodeTransfer, DropPhase, encodeTransfer,
} from "../../src/view_backend/web_transfer.mjs";

const fromText = text => new TextEncoder().encode(text);
const flush = () => new Promise(resolve => setImmediate(resolve));
const items = [
    new Map([
        ["application/x-keel-grid", Uint8Array.of(0, 12, 0, 255)],
        ["text/plain", fromText("Grüße")],
        ["text/html", fromText("<p>Grüße</p>")],
        ["text/tab-separated-values", fromText("a\tb")],
    ]),
    new Map([
        ["image/png", Uint8Array.of(137, 80, 0)],
        ["image/webp", Uint8Array.of(82, 73, 70, 70, 0)],
        ["image/jpeg", Uint8Array.of(255, 216, 0)],
    ]),
];

const wire = encodeTransfer(items);
assert.deepEqual(decodeTransfer(wire), items);
assert.throws(() => decodeTransfer(wire.slice(0, -1)));
assert.throws(() => encodeTransfer([new Map([["application/unknown", new Uint8Array()]])]));

const webEnvelope = "web application/x-keel-transfer-v1";
class ClipboardItem {
    constructor(values) {
        this.values = values;
        this.types = Object.keys(values);
    }
    static supports(type) { return type === webEnvelope; }
    async getType(type) { return this.values[type]; }
}

const clipboard = {
    data: [],
    async write(value) { this.data = value; },
    async read() { return this.data; },
};
const transfer = createWebTransfer({clipboard, ClipboardItem});
await transfer.writeClipboard(items);
assert.equal(clipboard.data.length, 1);
for (const type of ["text/html", "text/plain", "image/png", webEnvelope]) {
    assert.ok(clipboard.data[0].types.includes(type));
}
assert.deepEqual(await transfer.readClipboard(), items);
clipboard.data = [new ClipboardItem({"image/webp": new Blob([Uint8Array.of(0, 1)])})];
assert.deepEqual(await transfer.readClipboard(), [new Map([["image/webp", Uint8Array.of(0, 1)]])]);
class StandardClipboardItem extends ClipboardItem {
    static supports() { return false; }
}
const limited = createWebTransfer({clipboard, ClipboardItem: StandardClipboardItem});
await assert.rejects(limited.writeClipboard(items));
await limited.writeClipboard([new Map([["text/plain", fromText("plain")]])]);
assert.equal(await (await clipboard.data[0].getType("text/plain")).text(), "plain");

const memory = new WebAssembly.Memory({initial: 1});
new Uint8Array(memory.buffer, 100, wire.length).set(wire);
const bridge = createTransferImports(() => memory, transfer);
assert.equal(bridge.kovar_transfer_write(1, 100, wire.length - 1), 0);
const writing = bridge.kovar_transfer_write(1, 100, wire.length);
assert.equal(bridge.kovar_transfer_poll(writing), -1n);
await flush();
assert.equal(bridge.kovar_transfer_poll(writing), 0n);
bridge.kovar_transfer_destroy(writing);
assert.equal(bridge.kovar_transfer_poll(writing), -2n);

const reading = bridge.kovar_transfer_read(1);
await flush();
assert.equal(bridge.kovar_transfer_poll(reading), BigInt(wire.length));
memory.grow(1);
assert.equal(bridge.kovar_transfer_copy(reading, 1000, wire.length - 1), 0);
assert.equal(bridge.kovar_transfer_copy(reading, 1000, wire.length), 1);
assert.deepEqual(new Uint8Array(memory.buffer, 1000, wire.length), wire);
bridge.kovar_transfer_destroy(reading);
clipboard.write = async () => { throw new Error("Permission denied"); };
const failure = bridge.kovar_transfer_write(1, 100, wire.length);
await flush();
assert.equal(bridge.kovar_transfer_poll(failure), -2n);
bridge.kovar_transfer_destroy(failure);

class Element extends EventTarget {
    draggable = false;
    contains(element) { return element === this; }
    getBoundingClientRect() { return {left: 10, top: 20}; }
}
const data = {
    values: new Map(),
    files: [],
    get types() { return [...this.values.keys()]; },
    setData(type, value) { this.values.set(type, value); },
    getData(type) { return this.values.get(type) ?? ""; },
};
function send(element, type, dataTransfer = data, relatedTarget = null) {
    const event = new Event(type, {cancelable: true});
    Object.assign(event, {clientX: 35, clientY: 40, dataTransfer, relatedTarget});
    element.dispatchEvent(event);
    return event;
}
const source = new Element();
const unbindSource = bindDragSource(source, () => items);
assert.equal(source.draggable, true);
assert.equal(send(source, "dragstart").defaultPrevented, false);
assert.equal(data.getData("text/plain"), "Grüße");

const target = new Element();
const events = [];
const unbindTarget = bindDropTarget(target, event => { events.push(event); return true; });
assert.equal(send(target, "dragenter").defaultPrevented, true);
assert.deepEqual(events[0].items[0].get("image/webp"), new Uint8Array());
assert.equal(events[0].phase, DropPhase.Hover);
assert.deepEqual([events[0].x, events[0].y], [25, 20]);
send(target, "dragleave", data, target);
assert.equal(events.length, 1);
send(target, "dragleave");
assert.equal(events[1].phase, DropPhase.Leave);
assert.equal(send(target, "drop").defaultPrevented, false);
send(target, "dragover");
assert.equal(send(target, "drop").defaultPrevented, true);
await flush();
assert.equal(events.at(-1).phase, DropPhase.Drop);
assert.deepEqual(events.at(-1).items, items);

const fileData = {
    files: [new Blob([Uint8Array.of(255, 216, 0)], {type: "image/jpeg"})],
    items: [{type: "image/jpeg"}],
    types: ["Files"],
    getData: () => "",
};
send(target, "dragover", fileData);
send(target, "drop", fileData);
await flush();
assert.deepEqual(events.at(-1).items, [new Map([["image/jpeg", Uint8Array.of(255, 216, 0)]])]);
unbindTarget();
unbindSource();
assert.equal(source.draggable, false);
