import assert from "node:assert/strict";
import {
    bindDragSource, bindDropTarget, createTransferImports, createWebTransfer,
    decodeTransfer, DropPhase, encodeTransfer, readClipboardDataTransfer, TransferErrorCode,
} from "../../web/runtime/web_transfer.mjs";

const fromText = text => new TextEncoder().encode(text);
const flush = () => new Promise(resolve => setImmediate(resolve));
const items = [
    new Map([
        ["application/x-kova-grid", Uint8Array.of(0, 12, 0, 255)],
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

const webEnvelope = "web application/x-kova-transfer-v1";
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
assert.equal(bridge.kova_transfer_write(1, 100, wire.length - 1), 0);
const writing = bridge.kova_transfer_write(1, 100, wire.length);
assert.equal(bridge.kova_transfer_poll(writing), -1n);
await flush();
assert.equal(bridge.kova_transfer_poll(writing), 0n);
bridge.kova_transfer_destroy(writing);
assert.equal(bridge.kova_transfer_poll(writing), -2n);

const reading = bridge.kova_transfer_read(1);
await flush();
assert.equal(bridge.kova_transfer_poll(reading), BigInt(wire.length));
memory.grow(1);
assert.equal(bridge.kova_transfer_copy(reading, 1000, wire.length - 1), 0);
assert.equal(bridge.kova_transfer_copy(reading, 1000, wire.length), 1);
assert.deepEqual(new Uint8Array(memory.buffer, 1000, wire.length), wire);
bridge.kova_transfer_destroy(reading);
clipboard.write = async () => { throw new Error("Permission denied"); };
const failure = bridge.kova_transfer_write(1, 100, wire.length);
await flush();
assert.equal(bridge.kova_transfer_poll(failure), -2n);
bridge.kova_transfer_destroy(failure);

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

// Global dragend clears hover & accepted and is idempotent with dragleave, blur, and unmount.
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const unbind = bindDropTarget(dropTarget, event => { dropEvents.push(event); return true; });

    assert.equal(send(dropTarget, "dragenter").defaultPrevented, true);
    assert.equal(dropEvents.length, 1);
    assert.equal(dropEvents[0].phase, DropPhase.Hover);

    win.dispatchEvent(new Event("dragend"));
    assert.equal(dropEvents.length, 2);
    assert.equal(dropEvents[1].phase, DropPhase.Leave);
    assert.deepEqual([dropEvents[1].x, dropEvents[1].y], [25, 20]);
    assert.deepEqual(dropEvents[1].items, []);

    // Drop after dragend cancellation must not be accepted.
    assert.equal(send(dropTarget, "drop").defaultPrevented, false);

    // Subsequent dragend, blur, dragleave, and unmount must not emit duplicate Leave.
    win.dispatchEvent(new Event("dragend"));
    win.dispatchEvent(new Event("blur"));
    send(dropTarget, "dragleave");
    unbind();
    unbind();
    assert.equal(dropEvents.filter(e => e.phase === DropPhase.Leave).length, 1);
}

// Global window blur clears hover & accepted and prevents subsequent drop.
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const unbind = bindDropTarget(dropTarget, event => { dropEvents.push(event); return true; });

    assert.equal(send(dropTarget, "dragover").defaultPrevented, true);
    win.dispatchEvent(new Event("blur"));
    assert.equal(dropEvents.length, 2);
    assert.equal(dropEvents[1].phase, DropPhase.Leave);

    assert.equal(send(dropTarget, "drop").defaultPrevented, false);
    win.dispatchEvent(new Event("blur"));
    win.dispatchEvent(new Event("dragend"));
    unbind();
    assert.equal(dropEvents.filter(e => e.phase === DropPhase.Leave).length, 1);
}

// Unmounting while hovered resets state and emits Leave once (including re-entrant unbind).
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    let unbind;
    unbind = bindDropTarget(dropTarget, event => {
        dropEvents.push(event);
        if (event.phase === DropPhase.Leave) unbind();
        return true;
    });

    assert.equal(send(dropTarget, "dragenter").defaultPrevented, true);
    unbind();
    unbind();
    assert.equal(dropEvents.length, 2);
    assert.equal(dropEvents[1].phase, DropPhase.Leave);

    // Events after unmount are ignored.
    assert.equal(send(dropTarget, "dragenter").defaultPrevented, false);
    assert.equal(send(dropTarget, "drop").defaultPrevented, false);
    win.dispatchEvent(new Event("dragend"));
    win.dispatchEvent(new Event("blur"));
    assert.equal(dropEvents.length, 2);
}

// Normal dragleave followed by dragend and unmount emits only one Leave.
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const unbind = bindDropTarget(dropTarget, event => { dropEvents.push(event); return true; });

    send(dropTarget, "dragenter");
    send(dropTarget, "dragleave");
    win.dispatchEvent(new Event("dragend"));
    win.dispatchEvent(new Event("blur"));
    unbind();
    assert.equal(dropEvents.filter(e => e.phase === DropPhase.Leave).length, 1);
}

// Async drop Promise completing after unmount must not dispatch Drop or onError.
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const errors = [];
    const unbind = bindDropTarget(
        dropTarget,
        event => { dropEvents.push(event); return true; },
        err => { errors.push(err); },
    );

    let resolveBuffer;
    const deferredFile = {
        type: "image/jpeg",
        size: 3,
        arrayBuffer: () => new Promise(resolve => { resolveBuffer = resolve; }),
    };
    const deferredData = {
        files: [deferredFile],
        items: [{type: "image/jpeg"}],
        types: ["Files"],
        getData: () => "",
    };

    assert.equal(send(dropTarget, "dragover", deferredData).defaultPrevented, true);
    assert.equal(send(dropTarget, "drop", deferredData).defaultPrevented, true);
    unbind();

    // Unmounting after drop must not emit Leave, and resolving async drop must not emit Drop.
    resolveBuffer(Uint8Array.of(255, 216, 0).buffer);
    await flush();
    assert.equal(dropEvents.length, 1);
    assert.equal(dropEvents[0].phase, DropPhase.Hover);
    assert.equal(errors.length, 0);
}

// Async drop Promise rejecting after unmount must not invoke onError.
{
    const dropTarget = new Element();
    const errors = [];
    const unbind = bindDropTarget(
        dropTarget,
        () => true,
        err => { errors.push(err); },
    );

    let rejectBuffer;
    const deferredFile = {
        type: "image/jpeg",
        size: 3,
        arrayBuffer: () => new Promise((_, reject) => { rejectBuffer = reject; }),
    };
    const deferredData = {
        files: [deferredFile],
        items: [{type: "image/jpeg"}],
        types: ["Files"],
        getData: () => "",
    };

    send(dropTarget, "dragover", deferredData);
    send(dropTarget, "drop", deferredData);
    unbind();

    rejectBuffer(new Error("read failed"));
    await flush();
    assert.equal(errors.length, 0);
}

// Global dragend uses capture phase while blur stays non-capture, and both unbind with matching options.
{
    const added = [];
    const removed = [];
    const win = new EventTarget();
    const origAdd = win.addEventListener.bind(win);
    const origRemove = win.removeEventListener.bind(win);
    win.addEventListener = (type, listener, options) => {
        added.push({type, listener, options});
        return origAdd(type, listener, options);
    };
    win.removeEventListener = (type, listener, options) => {
        removed.push({type, listener, options});
        return origRemove(type, listener, options);
    };

    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const unbind = bindDropTarget(dropTarget, event => { dropEvents.push(event); return true; });

    assert.equal(added.length, 2);
    assert.equal(added[0].type, "dragend");
    assert.deepEqual(added[0].options, {capture: true});
    assert.equal(added[1].type, "blur");
    assert.equal(added[1].options, false);

    assert.equal(send(dropTarget, "dragover").defaultPrevented, true);
    unbind();

    assert.equal(removed.length, 2);
    assert.equal(removed[0].type, "dragend");
    assert.deepEqual(removed[0].options, {capture: true});
    assert.equal(removed[0].listener, added[0].listener);
    assert.equal(removed[1].type, "blur");
    assert.equal(removed[1].options, false);
    assert.equal(removed[1].listener, added[1].listener);
    assert.equal(dropEvents.filter(e => e.phase === DropPhase.Leave).length, 1);

    // After unbind, dispatching global dragend/blur must not trigger any further events.
    win.dispatchEvent(new Event("dragend"));
    win.dispatchEvent(new Event("blur"));
    assert.equal(dropEvents.length, 2);
}

// Normal async drop followed immediately by global dragend dispatches [Hover, Drop] without Leave.
{
    const win = new EventTarget();
    const dropTarget = new Element();
    dropTarget.ownerDocument = {defaultView: win};
    const dropEvents = [];
    const errors = [];
    const unbind = bindDropTarget(
        dropTarget,
        event => { dropEvents.push(event); return true; },
        err => { errors.push(err); },
    );

    let resolveBuffer;
    const deferredFile = {
        type: "image/jpeg",
        size: 3,
        arrayBuffer: () => new Promise(resolve => { resolveBuffer = resolve; }),
    };
    const deferredData = {
        files: [deferredFile],
        items: [{type: "image/jpeg"}],
        types: ["Files"],
        getData: () => "",
    };

    assert.equal(send(dropTarget, "dragover", deferredData).defaultPrevented, true);
    assert.equal(send(dropTarget, "drop", deferredData).defaultPrevented, true);
    win.dispatchEvent(new Event("dragend"));
    resolveBuffer(Uint8Array.of(255, 216, 0).buffer);
    await flush();

    assert.deepEqual(dropEvents.map(e => e.phase), [DropPhase.Hover, DropPhase.Drop]);
    assert.deepEqual(dropEvents[1].items, [new Map([["image/jpeg", Uint8Array.of(255, 216, 0)]])]);
    assert.equal(errors.length, 0);
    unbind();
}

// FINDING-3: O(1) size prechecks in readClipboardDataTransfer and createWebTransfer.readClipboard(limitBytes).
{
    let blobReads = 0;
    const oversizedBlob = {
        size: 16 * 1024 * 1024,
        async arrayBuffer() {
            blobReads += 1;
            return new ArrayBuffer(16 * 1024 * 1024);
        },
    };
    const boundedTransfer = createWebTransfer({
        clipboard: {
            async read() {
                return [{
                    types: ["text/plain"],
                    async getType() { return oversizedBlob; },
                }];
            },
        },
    });
    await assert.rejects(() => boundedTransfer.readClipboard(4096), RangeError);
    assert.equal(blobReads, 0);

    const readTextTransfer = createWebTransfer({
        clipboard: {
            async readText() { return "a".repeat(5000); },
        },
    });
    await assert.rejects(() => readTextTransfer.readClipboard(4096), RangeError);

    const oversizedTextData = {
        types: ["text/plain"],
        getData(mime) { return mime === "text/plain" ? "z".repeat(2048) : ""; },
    };
    const syncTextRes = readClipboardDataTransfer(oversizedTextData, 1024);
    assert.equal(syncTextRes.ok, false);
    assert.equal(syncTextRes.error, "ExceedsLimit");
    assert.equal(syncTextRes.code, TransferErrorCode.ExceedsLimit);
}

// ISSUE-1 regression: truncated/corrupted KVT1 webEnvelope within limit falls back to standard MIME.
{
    const truncatedWire = encodeTransfer([new Map([["text/plain", fromText("inner")]])]).slice(0, -2);
    const fallbackText = "fallback-plain-text";
    const corruptedTransfer = createWebTransfer({
        clipboard: {
            async read() {
                return [new ClipboardItem({
                    [webEnvelope]: new Blob([truncatedWire], {type: "application/x-kova-transfer-v1"}),
                    "text/plain": new Blob([fromText(fallbackText)], {type: "text/plain"}),
                })];
            },
        },
        ClipboardItem,
    });
    const res = await corruptedTransfer.readClipboard(65536);
    assert.deepEqual(res, [new Map([["text/plain", fromText(fallbackText)]])]);
}
