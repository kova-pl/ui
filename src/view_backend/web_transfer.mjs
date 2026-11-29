// Browser TransferData is an array of Map<MIME, Uint8Array>, one map per item.
const envelope = "application/x-keel-transfer-v1";
const webEnvelope = "web " + envelope;
const maxBytes = 64 * 1024 * 1024;
const maxItems = 256;
const maxFormats = 64;
const mandatory = new Set(["text/plain", "text/html", "image/png"]);
const standard = new Set([...mandatory, "text/tab-separated-values", "image/webp", "image/jpeg"]);
const encoder = new TextEncoder();
const decoder = new TextDecoder();
const magic = [75, 86, 84, 49]; // KVT1

export const DropPhase = Object.freeze({Hover: 0, Drop: 1, Leave: 2});

function supported(mime) {
    return standard.has(mime) || (mime !== envelope && mime.length <= 127 &&
        /^application\/x-keel-[a-z0-9_.-]+$/.test(mime));
}

export function encodeTransfer(items) {
    if (!Array.isArray(items) || items.length > maxItems) throw new TypeError("Invalid transfer items");
    let size = 8;
    const ordered = [];
    for (const item of items) {
        if (!(item instanceof Map) || !item.size || item.size > maxFormats) {
            throw new TypeError("Invalid transfer item");
        }
        const entries = [...item].sort(([a], [b]) => a < b ? -1 : a > b ? 1 : 0);
        ordered.push(entries);
        size += 4;
        for (const [mime, bytes] of entries) {
            if (typeof mime !== "string" || !supported(mime) || !(bytes instanceof Uint8Array)) {
                throw new TypeError("Invalid transfer representation");
            }
            size += 8 + mime.length + bytes.length;
            if (size > maxBytes) throw new RangeError("Transfer data is too large");
        }
    }
    const out = new Uint8Array(size);
    out.set(magic);
    const view = new DataView(out.buffer);
    let offset = 4;
    const put = value => {
        view.setUint32(offset, value, true);
        offset += 4;
    };
    put(items.length);
    for (const entries of ordered) {
        put(entries.length);
        for (const [mime, bytes] of entries) {
            put(mime.length);
            put(bytes.length);
            out.set(encoder.encode(mime), offset);
            offset += mime.length;
            out.set(bytes, offset);
            offset += bytes.length;
        }
    }
    return out;
}

export function decodeTransfer(bytes) {
    if (bytes.length < 8 || bytes.length > maxBytes || !magic.every((value, i) => bytes[i] === value)) {
        throw new TypeError("Invalid transfer envelope");
    }
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    let offset = 4;
    const take = () => {
        const value = view.getUint32(offset, true);
        offset += 4;
        return value;
    };
    const count = take();
    if (count > maxItems) throw new RangeError("Too many transfer items");
    const items = [];
    for (let i = 0; i < count; i++) {
        const count = take();
        if (!count || count > maxFormats) throw new RangeError("Invalid transfer format count");
        const item = new Map();
        for (let j = 0; j < count; j++) {
            const typeSize = take();
            const dataSize = take();
            if (typeSize > 127 || offset + typeSize + dataSize > bytes.length) {
                throw new RangeError("Truncated transfer representation");
            }
            const mime = decoder.decode(bytes.subarray(offset, offset + typeSize));
            if (!supported(mime) || item.has(mime)) throw new TypeError("Invalid transfer MIME type");
            offset += typeSize;
            item.set(mime, bytes.slice(offset, offset + dataSize));
            offset += dataSize;
        }
        items.push(item);
    }
    if (offset !== bytes.length) throw new TypeError("Trailing bytes in transfer envelope");
    return items;
}

function firstRepresentations(items) {
    const formats = new Map();
    for (const item of items) {
        for (const [mime, bytes] of item) {
            if (!formats.has(mime)) formats.set(mime, bytes);
        }
    }
    return formats;
}

export function createWebTransfer({
    clipboard = globalThis.navigator?.clipboard,
    ClipboardItem = globalThis.ClipboardItem,
} = {}) {
    return {
        async writeClipboard(items) {
            const bytes = encodeTransfer(items);
            if (!items.length) throw new TypeError("Empty clipboard write");
            const formats = firstRepresentations(items);
            if (!clipboard?.write || !ClipboardItem) {
                if (clipboard?.writeText && items.length === 1 && formats.size === 1 && formats.has("text/plain")) {
                    return clipboard.writeText(decoder.decode(formats.get("text/plain")));
                }
                throw new Error("Rich clipboard writes are unavailable");
            }
            const representations = Object.create(null);
            for (const [mime, value] of formats) {
                if (mandatory.has(mime) || ClipboardItem.supports?.(mime)) {
                    representations[mime] = new Blob([value], {type: mime});
                }
            }
            if (ClipboardItem.supports?.(webEnvelope)) {
                // One ClipboardItem works on systems that store only one item.
                // The custom representation preserves the full ordered transfer.
                representations[webEnvelope] = new Blob([bytes], {type: envelope});
            } else if (items.length > 1 || Object.keys(representations).length !== formats.size) {
                throw new Error("This browser cannot write all requested clipboard formats");
            }
            await clipboard.write([new ClipboardItem(representations)]);
        },

        async readClipboard() {
            if (!clipboard?.read) {
                if (clipboard?.readText) return [new Map([["text/plain", encoder.encode(await clipboard.readText())]])];
                throw new Error("Clipboard reads are unavailable");
            }
            const native = await clipboard.read();
            if (native.length > maxItems) throw new RangeError("Too many clipboard items");
            const items = [];
            let remaining = maxBytes - 8;
            for (const item of native) {
                if (item.types.includes(webEnvelope)) {
                    try {
                        const blob = await item.getType(webEnvelope);
                        if (blob.size <= maxBytes) return decodeTransfer(new Uint8Array(await blob.arrayBuffer()));
                    } catch { /* Try the standard representations. */ }
                }
                const formats = new Map();
                for (const type of item.types) {
                    const mime = type.startsWith("web ") ? type.slice(4) : type;
                    if (!supported(mime) || formats.has(mime)) continue;
                    if (formats.size >= maxFormats) throw new RangeError("Too many clipboard formats");
                    const blob = await item.getType(type);
                    remaining -= blob.size + mime.length + 12;
                    if (remaining < 0) throw new RangeError("Clipboard data is too large");
                    formats.set(mime, new Uint8Array(await blob.arrayBuffer()));
                }
                if (formats.size) items.push(formats);
            }
            return items;
        },
    };
}

// Use as the transfer host imports for a wasm32 instance. The Kova Transfer
// value receives endpoint 1 from its host. Keep each ticket until destroyed.
export function createTransferImports(memory, transfer = createWebTransfer()) {
    const tickets = new Map();
    let next = 1;
    const view = (pointer, size) => {
        if (!pointer || (size >>> 0) > maxBytes) throw new RangeError("Invalid transfer buffer");
        return new Uint8Array(memory().buffer, pointer >>> 0, size >>> 0);
    };
    const start = operation => {
        if (next > 0x7fffffff) return 0;
        const id = next++;
        const ticket = {status: -1n, bytes: null};
        tickets.set(id, ticket);
        try {
            // Begin the browser operation during the user's activation.
            Promise.resolve(operation()).then(bytes => {
                ticket.bytes = bytes;
                ticket.status = BigInt(bytes?.length ?? 0);
            }, () => { ticket.status = -2n; });
        } catch {
            ticket.status = -2n;
        }
        return id;
    };
    return {
        kovar_transfer_write(endpoint, pointer, length) {
            if (endpoint !== 1) return 0;
            try {
                const data = decodeTransfer(view(pointer, length));
                if (!data.length) return 0;
                return start(async () => { await transfer.writeClipboard(data); });
            } catch { return 0; }
        },
        kovar_transfer_read(endpoint) {
            return endpoint === 1 ? start(async () => encodeTransfer(await transfer.readClipboard())) : 0;
        },
        kovar_transfer_poll(id) { return tickets.get(id)?.status ?? -2n; },
        kovar_transfer_copy(id, pointer, length) {
            const bytes = tickets.get(id)?.bytes;
            if (!bytes || bytes.length !== length) return 0;
            try { view(pointer, length).set(bytes); return 1; }
            catch { return 0; }
        },
        kovar_transfer_destroy(id) { tickets.delete(id); },
    };
}

function base64(bytes) {
    let text = "";
    for (let offset = 0; offset < bytes.length; offset += 0x4000) {
        text += String.fromCharCode(...bytes.subarray(offset, offset + 0x4000));
    }
    return btoa(text);
}

// Attach an HTML drag source. The supplier is called during dragstart.
export function bindDragSource(element, itemsForDrag) {
    const wasDraggable = element.draggable;
    element.draggable = true;
    const start = event => {
        try {
            const items = itemsForDrag(event);
            if (!event.dataTransfer || !items.length) throw new Error("No drag data");
            const data = event.dataTransfer;
            data.setData(envelope, base64(encodeTransfer(items)));
            for (const [mime, bytes] of firstRepresentations(items)) {
                // Publish text for ordinary drop targets and MIME names for hover.
                data.setData(mime, mime.startsWith("text/") ? decoder.decode(bytes) : "");
            }
            data.effectAllowed = "copy";
        } catch {
            event.preventDefault();
        }
    };
    element.addEventListener("dragstart", start);
    return () => {
        element.removeEventListener("dragstart", start);
        element.draggable = wasDraggable;
    };
}

function offeredTypes(data) {
    return [...new Set([...data.types, ...Array.from(data.items ?? [], item => item.type)])]
        .filter(supported).slice(0, maxFormats);
}

function dropData(data) {
    const payload = data.getData(envelope);
    if (payload && payload.length <= Math.ceil(maxBytes / 3) * 4) {
        try { return Promise.resolve(decodeTransfer(Uint8Array.from(atob(payload), byte => byte.charCodeAt(0)))); }
        catch { /* Try standard text and files from the event. */ }
    }
    // The data store is readable only during the event. Capture strings and
    // file handles before awaiting arrayBuffer().
    const text = new Map();
    let remaining = maxBytes - 8;
    for (const mime of offeredTypes(data)) {
        if (!mime.startsWith("text/")) continue;
        const bytes = encoder.encode(data.getData(mime));
        remaining -= bytes.length + mime.length + 12;
        if (remaining < 0) throw new RangeError("Drop data is too large");
        text.set(mime, bytes);
    }
    const files = Array.from(data.files).filter(file => supported(file.type));
    if (files.length + Number(text.size > 0) > maxItems) throw new RangeError("Too many dropped items");
    for (const file of files) {
        remaining -= file.size + file.type.length + 12;
        if (remaining < 0) throw new RangeError("Drop data is too large");
    }
    return Promise.all(files.map(async file => new Map([[file.type, new Uint8Array(await file.arrayBuffer())]])))
        .then(items => text.size ? [text, ...items] : items);
}

// The callback returns true from Hover to allow the browser's Drop event.
export function bindDropTarget(element, onDrop, onError = () => {}) {
    let enabled = true;
    let hovered = false;
    let accepted = false;
    let last = {x: 0, y: 0};
    const position = event => {
        const bounds = element.getBoundingClientRect();
        return {x: event.clientX - bounds.left, y: event.clientY - bounds.top};
    };
    const hover = event => {
        if (!event.dataTransfer || event.defaultPrevented) return;
        last = position(event);
        hovered = true;
        const types = offeredTypes(event.dataTransfer);
        const items = types.length ? [new Map(types.map(mime => [mime, new Uint8Array()]))] : [];
        try {
            accepted = false;
            if (onDrop({...last, phase: DropPhase.Hover, items})) {
                accepted = true;
                event.preventDefault();
                event.dataTransfer.dropEffect = "copy";
            }
        } catch (error) { onError(error); }
    };
    const leave = event => {
        if (!hovered || (event.relatedTarget && element.contains(event.relatedTarget))) return;
        hovered = accepted = false;
        try { onDrop({...last, phase: DropPhase.Leave, items: []}); }
        catch (error) { onError(error); }
    };
    const drop = event => {
        if (!event.dataTransfer || !accepted || event.defaultPrevented) return;
        event.preventDefault();
        hovered = accepted = false;
        const point = position(event);
        try {
            dropData(event.dataTransfer).then(items => {
                if (enabled) onDrop({...point, phase: DropPhase.Drop, items});
            }).catch(error => { if (enabled) onError(error); });
        } catch (error) { onError(error); }
    };
    const listeners = {dragenter: hover, dragover: hover, dragleave: leave, drop};
    for (const [name, listener] of Object.entries(listeners)) element.addEventListener(name, listener);
    return () => {
        enabled = false;
        for (const [name, listener] of Object.entries(listeners)) element.removeEventListener(name, listener);
    };
}
