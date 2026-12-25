// Browser TransferData is an array of Map<MIME, Uint8Array>, one map per item.
const envelope = "application/x-kova-transfer-v1";
const webEnvelope = "web " + envelope;
const maxBytes = 64 * 1024 * 1024;
const maxItems = 256;
const maxFormats = 64;
const mandatory = new Set(["text/plain", "text/html", "image/png"]);
const standard = new Set([...mandatory, "text/tab-separated-values", "image/webp", "image/jpeg"]);
const encoder = new TextEncoder();
const decoder = new TextDecoder();
const magic = [75, 86, 84, 49]; // KVT1

export const DEFAULT_CLIPBOARD_LIMIT_BYTES = 65536; // 64 KiB, aligned with x/ui/transfer.kova
export const MAX_CLIPBOARD_LIMIT_BYTES = maxBytes;
export const DropPhase = Object.freeze({Hover: 0, Drop: 1, Leave: 2});

// Status codes aligned with x/ui/transfer.kova ClipboardRead/ClipboardWrite.poll & AsyncClipboardService.
export const TransferErrorCode = Object.freeze({
    Ok: 0,
    Pending: -1,
    Empty: -2,
    ExceedsLimit: -3,
    Unavailable: -4,
    PermissionDenied: -5,
    Cancelled: -6,
    StaleOwner: -7,
    InvalidData: -8,
    Host: -9,
});

export const TransferErrorName = Object.freeze({
    [TransferErrorCode.Empty]: "Empty",
    [TransferErrorCode.ExceedsLimit]: "ExceedsLimit",
    [TransferErrorCode.Unavailable]: "Unavailable",
    [TransferErrorCode.PermissionDenied]: "PermissionDenied",
    [TransferErrorCode.Cancelled]: "Cancelled",
    [TransferErrorCode.StaleOwner]: "StaleOwner",
    [TransferErrorCode.InvalidData]: "InvalidData",
    [TransferErrorCode.Host]: "Host",
});

function supported(mime) {
    return standard.has(mime) || (mime !== envelope && mime.length <= 127 &&
        /^application\/x-kova-[a-z0-9_.-]+$/.test(mime));
}

export function classifyClipboardError(error) {
    if (!error) return {name: "Host", code: TransferErrorCode.Host};
    if (error.transferError && typeof error.code === "number") {
        return {name: error.transferError, code: error.code};
    }
    const name = String(error.name ?? "");
    const msg = String(error.message ?? "");
    if (name === "NotAllowedError" || name === "SecurityError" || /permission|denied|not allowed/i.test(msg)) {
        return {name: "PermissionDenied", code: TransferErrorCode.PermissionDenied};
    }
    if (name === "AbortError" || /cancel/i.test(msg)) {
        return {name: "Cancelled", code: TransferErrorCode.Cancelled};
    }
    if (error instanceof RangeError || /too large|exceeds|limit/i.test(msg)) {
        return {name: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
    }
    if (/unavailable/i.test(msg)) {
        return {name: "Unavailable", code: TransferErrorCode.Unavailable};
    }
    if (name === "NotFoundError" || /empty/i.test(msg)) {
        return {name: "Empty", code: TransferErrorCode.Empty};
    }
    if (error instanceof TypeError || /invalid/i.test(msg)) {
        return {name: "InvalidData", code: TransferErrorCode.InvalidData};
    }
    return {name: "Host", code: TransferErrorCode.Host};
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

function totalPayloadBytes(items) {
    let total = 0;
    for (const item of items) {
        for (const [, bytes] of item) total += bytes.length;
    }
    return total;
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

        async readClipboard(limitBytes = maxBytes) {
            const limit = Number.isFinite(limitBytes) && limitBytes > 0
                ? Math.min(limitBytes, maxBytes)
                : maxBytes;
            if (!clipboard?.read) {
                if (clipboard?.readText) {
                    const text = await clipboard.readText();
                    if (text.length > limit) throw new RangeError("Clipboard data is too large");
                    const bytes = encoder.encode(text);
                    if (bytes.length > limit) throw new RangeError("Clipboard data is too large");
                    return [new Map([["text/plain", bytes]])];
                }
                throw new Error("Clipboard reads are unavailable");
            }
            const native = await clipboard.read();
            if (native.length > maxItems) throw new RangeError("Too many clipboard items");
            const items = [];
            let remaining = limit - 8;
            for (const item of native) {
                if (item.types.includes(webEnvelope)) {
                    let blob = null;
                    try {
                        blob = await item.getType(webEnvelope);
                    } catch { /* Try the standard representations. */ }
                    if (blob) {
                        if (blob.size > limit) throw new RangeError("Clipboard data is too large");
                        try {
                            return decodeTransfer(new Uint8Array(await blob.arrayBuffer()));
                        } catch { /* Try the standard representations. */ }
                    }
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
export function createTransferImports(memory, transfer = createWebTransfer(), {detailedErrors = false} = {}) {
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
            }, err => {
                ticket.status = detailedErrors ? BigInt(classifyClipboardError(err).code) : -2n;
            });
        } catch (err) {
            ticket.status = detailedErrors ? BigInt(classifyClipboardError(err).code) : -2n;
        }
        return id;
    };
    return {
        kova_transfer_write(endpoint, pointer, length) {
            if (endpoint !== 1) return 0;
            try {
                const data = decodeTransfer(view(pointer, length));
                if (!data.length) return 0;
                return start(async () => { await transfer.writeClipboard(data); });
            } catch { return 0; }
        },
        kova_transfer_read(endpoint) {
            return endpoint === 1 ? start(async () => encodeTransfer(await transfer.readClipboard())) : 0;
        },
        kova_transfer_poll(id) { return tickets.get(id)?.status ?? -2n; },
        kova_transfer_copy(id, pointer, length) {
            const bytes = tickets.get(id)?.bytes;
            if (!bytes || bytes.length !== length) return 0;
            try { view(pointer, length).set(bytes); return 1; }
            catch { return 0; }
        },
        kova_transfer_destroy(id) { tickets.delete(id); },
    };
}

function base64(bytes) {
    let text = "";
    for (let offset = 0; offset < bytes.length; offset += 0x4000) {
        text += String.fromCharCode(...bytes.subarray(offset, offset + 0x4000));
    }
    return btoa(text);
}

function fromBase64(payload) {
    return Uint8Array.from(atob(payload), byte => byte.charCodeAt(0));
}

// Synchronous KVT1 multi-format write into ClipboardEvent.clipboardData inside copy/cut gestures.
export function writeClipboardDataTransfer(clipboardData, items, maxLimitBytes = DEFAULT_CLIPBOARD_LIMIT_BYTES) {
    if (!clipboardData || typeof clipboardData.setData !== "function") {
        return {ok: false, error: "Unavailable", code: TransferErrorCode.Unavailable};
    }
    if (!Array.isArray(items) || !items.length) {
        return {ok: false, error: "Empty", code: TransferErrorCode.Empty};
    }
    const wire = encodeTransfer(items);
    const payloadSize = totalPayloadBytes(items);
    if (wire.length > maxLimitBytes || payloadSize > maxLimitBytes) {
        return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
    }
    clipboardData.setData(envelope, base64(wire));
    for (const [mime, bytes] of firstRepresentations(items)) {
        if (mime.startsWith("text/")) clipboardData.setData(mime, decoder.decode(bytes));
    }
    return {ok: true, byteLen: wire.length, wire};
}

// Synchronous KVT1 / text read from ClipboardEvent.clipboardData inside paste gestures.
export function readClipboardDataTransfer(clipboardData, maxLimitBytes = DEFAULT_CLIPBOARD_LIMIT_BYTES) {
    if (!clipboardData || typeof clipboardData.getData !== "function") {
        return {ok: false, error: "Unavailable", code: TransferErrorCode.Unavailable};
    }
    const rawEnvelope = clipboardData.getData(envelope);
    if (rawEnvelope) {
        if (rawEnvelope.length > Math.ceil(maxLimitBytes / 3) * 4 + 4) {
            return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
        }
        try {
            const wire = fromBase64(rawEnvelope);
            if (wire.length > maxLimitBytes) {
                return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
            }
            const items = decodeTransfer(wire);
            return {ok: true, items, wire, byteLen: wire.length};
        } catch { /* Fall back to standard MIME entries below. */ }
    }
    const formats = new Map();
    const types = Array.isArray(clipboardData.types) ? clipboardData.types : [];
    let total = 0;
    for (const mime of types) {
        if (!supported(mime) || !mime.startsWith("text/") || formats.has(mime)) continue;
        const text = clipboardData.getData(mime);
        if (!text) continue;
        if (text.length > maxLimitBytes - total) {
            return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
        }
        const bytes = encoder.encode(text);
        total += bytes.length;
        if (total > maxLimitBytes) {
            return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
        }
        formats.set(mime, bytes);
    }
    if (!formats.size) return {ok: false, error: "Empty", code: TransferErrorCode.Empty};
    const items = [formats];
    const wire = encodeTransfer(items);
    if (wire.length > maxLimitBytes) {
        return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
    }
    return {ok: true, items, wire, byteLen: wire.length};
}

/**
 * Browser AsyncClipboardService coordinator bridging navigator.clipboard / ClipboardEvent.clipboardData
 * with KVT1 envelopes, 64 KiB default limit, (ownerToken, generation) fencing, and honest PermissionDenied receipts.
 */
export function createAsyncClipboardBridge({
    transfer,
    clipboard = globalThis.navigator?.clipboard,
    ClipboardItem = globalThis.ClipboardItem,
    defaultLimitBytes = DEFAULT_CLIPBOARD_LIMIT_BYTES,
} = {}) {
    const webTransfer = transfer ?? createWebTransfer({clipboard, ClipboardItem});
    const requests = new Map();
    let nextId = 1;

    const validateLimit = maxBytes => {
        const limit = maxBytes ?? defaultLimitBytes;
        return Number.isFinite(limit) && limit > 0 && limit <= MAX_CLIPBOARD_LIMIT_BYTES ? limit : 0;
    };

    const makeSnapshot = (entry, items, wire) => {
        const first = firstRepresentations(items);
        const preferredMime = entry.mime && first.has(entry.mime)
            ? entry.mime
            : (first.has("text/plain") ? "text/plain" : first.keys().next().value ?? "");
        const preferredBytes = preferredMime ? first.get(preferredMime) : new Uint8Array();
        const text = preferredMime.startsWith("text/") ? decoder.decode(preferredBytes) : "";
        return Object.freeze({
            snapshotId: entry.requestId,
            mime: preferredMime,
            text,
            items,
            wire,
            byteLen: wire.length,
            ownerToken: entry.ownerToken,
            generation: entry.generation,
        });
    };

    return {
        defaultLimitBytes,
        async writeInGesture({
            items,
            ownerToken,
            generation,
            activeOwnerToken = ownerToken,
            activeGeneration = generation,
            maxBytes = defaultLimitBytes,
            clipboardData = null,
        } = {}) {
            if (!ownerToken || !generation) {
                return {ok: false, error: "InvalidData", code: TransferErrorCode.InvalidData};
            }
            if (ownerToken !== activeOwnerToken || generation !== activeGeneration) {
                return {ok: false, error: "StaleOwner", code: TransferErrorCode.StaleOwner};
            }
            const limit = validateLimit(maxBytes);
            if (!limit) return {ok: false, error: "InvalidData", code: TransferErrorCode.InvalidData};
            if (!Array.isArray(items) || !items.length) {
                return {ok: false, error: "Empty", code: TransferErrorCode.Empty};
            }
            let wire;
            try {
                wire = encodeTransfer(items);
            } catch (err) {
                const {name, code} = classifyClipboardError(err);
                return {ok: false, error: name, code};
            }
            if (wire.length > limit || totalPayloadBytes(items) > limit) {
                return {ok: false, error: "ExceedsLimit", code: TransferErrorCode.ExceedsLimit};
            }
            if (clipboardData) {
                return writeClipboardDataTransfer(clipboardData, items, limit);
            }
            try {
                await webTransfer.writeClipboard(items);
                return {ok: true, byteLen: wire.length, ownerToken, generation};
            } catch (err) {
                const {name, code} = classifyClipboardError(err);
                return {ok: false, error: name, code};
            }
        },

        beginRead({
            ownerToken,
            generation,
            mime = "text/plain",
            maxBytes = defaultLimitBytes,
            clipboardData = null,
        } = {}) {
            const limit = validateLimit(maxBytes);
            if (!ownerToken || !generation || !limit) {
                return {ok: false, error: "InvalidData", code: TransferErrorCode.InvalidData};
            }
            const requestId = nextId++;
            const entry = {
                requestId,
                ownerToken,
                generation,
                mime,
                maxBytes: limit,
                state: "Pending",
                snapshot: null,
                error: null,
                code: TransferErrorCode.Pending,
                promise: null,
            };
            requests.set(requestId, entry);

            const finishWithItems = (items, wire) => {
                if (entry.state !== "Pending") return;
                if (!items.length) {
                    entry.state = "Failed";
                    entry.error = "Empty";
                    entry.code = TransferErrorCode.Empty;
                    return;
                }
                const payloadBytes = totalPayloadBytes(items);
                if (wire.length > entry.maxBytes || payloadBytes > entry.maxBytes) {
                    entry.state = "Failed";
                    entry.error = "ExceedsLimit";
                    entry.code = TransferErrorCode.ExceedsLimit;
                    return;
                }
                entry.state = "Ready";
                entry.code = TransferErrorCode.Ok;
                entry.snapshot = makeSnapshot(entry, items, wire);
            };

            if (clipboardData) {
                const syncRes = readClipboardDataTransfer(clipboardData, limit);
                if (syncRes.ok) {
                    finishWithItems(syncRes.items, syncRes.wire);
                } else {
                    entry.state = "Failed";
                    entry.error = syncRes.error;
                    entry.code = syncRes.code;
                }
                entry.promise = Promise.resolve();
            } else {
                entry.promise = Promise.resolve().then(async () => {
                    const items = await webTransfer.readClipboard(entry.maxBytes);
                    if (entry.state !== "Pending") return;
                    if (!items.length) {
                        entry.state = "Failed";
                        entry.error = "Empty";
                        entry.code = TransferErrorCode.Empty;
                        return;
                    }
                    const wire = encodeTransfer(items);
                    finishWithItems(items, wire);
                }).catch(err => {
                    if (entry.state !== "Pending") return;
                    const {name, code} = classifyClipboardError(err);
                    entry.state = "Failed";
                    entry.error = name;
                    entry.code = code;
                });
            }

            return {
                ok: true,
                request: {requestId, ownerToken, generation, done: entry.promise},
            };
        },

        cancel(requestId) {
            const entry = requests.get(requestId);
            if (!entry || entry.state === "Cancelled") return false;
            entry.state = "Cancelled";
            entry.snapshot = null;
            entry.error = "Cancelled";
            entry.code = TransferErrorCode.Cancelled;
            return true;
        },

        pollSnapshot(requestId, activeOwnerToken, activeGeneration) {
            const entry = requests.get(requestId);
            if (!entry) return {ok: false, error: "StaleOwner", code: TransferErrorCode.StaleOwner};
            if (
                !activeOwnerToken || !activeGeneration ||
                entry.ownerToken !== activeOwnerToken ||
                entry.generation !== activeGeneration
            ) {
                return {ok: false, error: "StaleOwner", code: TransferErrorCode.StaleOwner};
            }
            if (entry.state === "Pending") {
                return {ok: true, pending: true, snapshot: null, code: TransferErrorCode.Pending};
            }
            if (entry.state === "Cancelled") {
                return {ok: false, error: "Cancelled", code: TransferErrorCode.Cancelled};
            }
            if (entry.state === "Failed") {
                return {ok: false, error: entry.error ?? "Host", code: entry.code};
            }
            return {ok: true, pending: false, snapshot: entry.snapshot, code: TransferErrorCode.Ok};
        },

        releaseRequest(requestId) {
            return requests.delete(requestId);
        },
    };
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
        try { return Promise.resolve(decodeTransfer(fromBase64(payload))); }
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
export function bindDropTarget(element, onDrop, onError = () => {}, {globalTarget} = {}) {
    let enabled = true;
    let hovered = false;
    let accepted = false;
    let last = {x: 0, y: 0};
    const position = event => {
        const bounds = element.getBoundingClientRect();
        return {x: event.clientX - bounds.left, y: event.clientY - bounds.top};
    };
    const clearHover = () => {
        if (!hovered) {
            accepted = false;
            return;
        }
        hovered = accepted = false;
        try { onDrop({...last, phase: DropPhase.Leave, items: []}); }
        catch (error) { onError(error); }
    };
    const hover = event => {
        if (!enabled || !event.dataTransfer || event.defaultPrevented) return;
        last = position(event);
        hovered = true;
        const types = offeredTypes(event.dataTransfer);
        const items = types.length ? [new Map(types.map(mime => [mime, new Uint8Array()]))] : [];
        try {
            accepted = false;
            if (onDrop({...last, phase: DropPhase.Hover, items}) && enabled) {
                accepted = true;
                event.preventDefault();
                event.dataTransfer.dropEffect = "copy";
            }
        } catch (error) { if (enabled) onError(error); }
    };
    const leave = event => {
        if (!enabled || !hovered || (event.relatedTarget && element.contains(event.relatedTarget))) return;
        clearHover();
    };
    const cancel = () => {
        if (!enabled) return;
        clearHover();
    };
    const drop = event => {
        if (!enabled || !event.dataTransfer || !accepted || event.defaultPrevented) return;
        event.preventDefault();
        hovered = accepted = false;
        const point = position(event);
        try {
            dropData(event.dataTransfer).then(items => {
                if (enabled) onDrop({...point, phase: DropPhase.Drop, items});
            }).catch(error => { if (enabled) onError(error); });
        } catch (error) { if (enabled) onError(error); }
    };
    const listeners = {dragenter: hover, dragover: hover, dragleave: leave, dragend: cancel, drop};
    const globalListeners = [
        ["dragend", cancel, {capture: true}],
        ["blur", cancel, false],
    ];
    const host = globalTarget ?? element.ownerDocument?.defaultView ?? globalThis.window ?? null;
    for (const [name, listener] of Object.entries(listeners)) element.addEventListener(name, listener);
    if (host && typeof host.addEventListener === "function") {
        for (const [name, listener, options] of globalListeners) host.addEventListener(name, listener, options);
    }
    return () => {
        if (!enabled) return;
        enabled = false;
        for (const [name, listener] of Object.entries(listeners)) element.removeEventListener(name, listener);
        if (host && typeof host.removeEventListener === "function") {
            for (const [name, listener, options] of globalListeners) host.removeEventListener(name, listener, options);
        }
        clearHover();
    };
}
