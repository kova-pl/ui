import assert from "node:assert/strict"
import {createHash} from "node:crypto"
import {readdirSync, readFileSync} from "node:fs"
import {join} from "node:path"
import test from "node:test"
import {fileURLToPath} from "node:url"
import {gzipSync} from "node:zlib"

const rootDir = fileURLToPath(new URL("../..", import.meta.url))
const schema = JSON.parse(readFileSync(join(rootDir, "contracts/web-pal-v1.schema.json"), "utf8"))
const contract = JSON.parse(readFileSync(join(rootDir, "contracts/web-pal-v1.json"), "utf8"))

const WASM_TYPE_OPCODES = new Map([
  ["i32", 0x7f],
  ["i64", 0x7e],
  ["f32", 0x7d],
  ["f64", 0x7c],
])

function encodeUleb128(value) {
  assert.ok(Number.isInteger(value) && value >= 0)
  const out = []
  let remaining = value
  do {
    let byte = remaining & 0x7f
    remaining >>>= 7
    if (remaining !== 0) byte |= 0x80
    out.push(byte)
  } while (remaining !== 0)
  return out
}

function encodeUtf8String(text) {
  const bytes = new TextEncoder().encode(text)
  return [...encodeUleb128(bytes.length), ...bytes]
}

function encodeSection(sectionId, payloadBytes) {
  return [sectionId, ...encodeUleb128(payloadBytes.length), ...payloadBytes]
}

function buildSyntheticContractWasm(importList, exportList) {
  const types = []
  const importEntries = []

  for (const imp of importList) {
    const paramOpcodes = imp.params.map(p => {
      const code = WASM_TYPE_OPCODES.get(p.wasm_type)
      assert.notEqual(code, undefined, `invalid Wasm param type ${p.wasm_type} on ${imp.name}`)
      return code
    })
    const resultOpcodes = imp.results.map(r => {
      const code = WASM_TYPE_OPCODES.get(r)
      assert.notEqual(code, undefined, `invalid Wasm result type ${r} on ${imp.name}`)
      return code
    })
    const typeIdx = types.length
    types.push([
      0x60,
      ...encodeUleb128(paramOpcodes.length),
      ...paramOpcodes,
      ...encodeUleb128(resultOpcodes.length),
      ...resultOpcodes,
    ])
    importEntries.push([
      ...encodeUtf8String(imp.module),
      ...encodeUtf8String(imp.name),
      0x00,
      ...encodeUleb128(typeIdx),
    ])
  }

  const fnExports = exportList.filter(e => e.kind === "function")
  const fnTypeIndices = []
  const codeBodies = []
  const defaultConstFor = t => {
    if (t === "i32") return [0x41, 0x01]
    if (t === "i64") return [0x42, 0x01]
    if (t === "f32") return [0x43, 0x00, 0x00, 0x80, 0x3f]
    if (t === "f64") return [0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f]
    throw new Error(`unsupported export return type ${t}`)
  }

  for (const exp of fnExports) {
    const paramOpcodes = exp.params.map(p => WASM_TYPE_OPCODES.get(p.wasm_type))
    const resultOpcodes = exp.results.map(r => WASM_TYPE_OPCODES.get(r))
    const typeIdx = types.length
    types.push([
      0x60,
      ...encodeUleb128(paramOpcodes.length),
      ...paramOpcodes,
      ...encodeUleb128(resultOpcodes.length),
      ...resultOpcodes,
    ])
    fnTypeIndices.push(typeIdx)
    const bodyInstrs = exp.results.length === 1 ? [...defaultConstFor(exp.results[0]), 0x0b] : [0x0b]
    const fnBody = [0x00, ...bodyInstrs]
    codeBodies.push([...encodeUleb128(fnBody.length), ...fnBody])
  }

  const typeSection = encodeSection(1, [
    ...encodeUleb128(types.length),
    ...types.flat(),
  ])
  const importSection = encodeSection(2, [
    ...encodeUleb128(importEntries.length),
    ...importEntries.flat(),
  ])
  const funcSection = encodeSection(3, [
    ...encodeUleb128(fnTypeIndices.length),
    ...fnTypeIndices.flatMap(encodeUleb128),
  ])
  // Memory section: 1 linear memory, initial 1 page (64 KiB), max 16 pages.
  const memorySection = encodeSection(5, [0x01, 0x01, 0x01, 0x10])

  const exportRecords = [
    [...encodeUtf8String("memory"), 0x02, 0x00],
    ...fnExports.map((exp, i) => [
      ...encodeUtf8String(exp.name),
      0x00,
      ...encodeUleb128(importList.length + i),
    ]),
  ]
  const exportSection = encodeSection(7, [
    ...encodeUleb128(exportRecords.length),
    ...exportRecords.flat(),
  ])
  const codeSection = encodeSection(10, [
    ...encodeUleb128(codeBodies.length),
    ...codeBodies.flat(),
  ])

  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSection,
    ...importSection,
    ...funcSection,
    ...memorySection,
    ...exportSection,
    ...codeSection,
  ])
}

test("kova:web_pal v1 contract manifest aligns with frozen C11 host ABI and Wasm binary signatures", () => {
  assert.equal(schema.$schema, "https://json-schema.org/draft/2020-12/schema")
  assert.equal(contract.id, "kova.ui.web_pal.v1")
  assert.equal(contract.import_namespace, "kova:web_pal")
  assert.equal(contract.abi_version, 1)
  assert.equal(contract.wasm_target, "wasm32-unknown-unknown")

  const hostAbiBytes = readFileSync(join(rootDir, contract.frozen_c_host_abi.header_path))
  const hostSha = createHash("sha256").update(hostAbiBytes).digest("hex")
  assert.equal(hostSha, contract.frozen_c_host_abi.sha256)
  assert.equal(contract.frozen_c_host_abi.modified, false)

  const allImports = contract.import_families.flatMap(f => f.imports)
  assert.ok(allImports.length >= 25)
  for (const imp of allImports) {
    assert.equal(imp.module, "kova:web_pal")
    assert.equal(imp.blocking, false)
    assert.equal(imp.reentrant_into_wasm, false)
  }

  // Compile all frozen kova:web_pal signatures through V8 WebAssembly.Module to prove binary legality.
  const wasmBytes = buildSyntheticContractWasm(allImports, contract.wasm_exports)
  const compiled = new WebAssembly.Module(wasmBytes)
  const reflectedImports = WebAssembly.Module.imports(compiled)
  assert.equal(reflectedImports.length, allImports.length)
  for (let i = 0; i < allImports.length; i++) {
    assert.deepEqual(reflectedImports[i], {
      module: "kova:web_pal",
      name: allImports[i].name,
      kind: "function",
    })
  }

  const hostStubs = Object.fromEntries(allImports.map(imp => [
    imp.name,
    (...args) => {
      assert.equal(args.length, imp.params.length)
      if (imp.results.length === 0) return undefined
      return imp.results[0] === "i64" ? 0n : 0
    },
  ]))
  const instance = new WebAssembly.Instance(compiled, {"kova:web_pal": hostStubs})
  assert.equal(instance.exports.kova_web_abi_version(), 1)
  assert.ok(instance.exports.memory instanceof WebAssembly.Memory)
})

test("memory.grow fresh-buffer lookup survives buffer detachment across caller_allocated_out_buf copies", () => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 8})
  const staleBeforeGrow = new Uint8Array(memory.buffer)
  const payload = new TextEncoder().encode("KVT1-memory-grow-safe")

  // Simulate host ticket created before Wasm executes memory.grow(2).
  const copyOutSafe = (dstPtr, dstLen) => {
    const buf = memory.buffer
    if (!dstPtr || (dstPtr >>> 0) + (dstLen >>> 0) > buf.byteLength) return -3
    new Uint8Array(buf, dstPtr >>> 0, dstLen >>> 0).set(payload)
    return 0
  }

  memory.grow(2)
  assert.equal(staleBeforeGrow.byteLength, 0, "prior ArrayBuffer view detaches on memory.grow")
  assert.equal(copyOutSafe(70000, payload.length), 0)
  assert.deepEqual(new Uint8Array(memory.buffer, 70000, payload.length), payload)
  assert.equal(copyOutSafe(0, payload.length), -3)
  assert.equal(copyOutSafe(memory.buffer.byteLength - 4, payload.length), -3)
})

test("cross-platform consistency matrix enforces Pure-Kova Wasm red-line ownership", () => {
  const byId = new Map(contract.consistency_matrix.map(entry => [entry.subsystem_id, entry]))
  for (const mustBePureKova of [
    "reactive_graph_and_controller",
    "flex_grid_layout",
    "uax_and_text_layout",
    "display_list_rendertape_and_damage",
    "scroll_domain",
  ]) {
    const entry = byId.get(mustBePureKova)
    assert.ok(entry, `missing required subsystem ${mustBePureKova}`)
    assert.equal(
      entry.execution_owner,
      "pure_kova_wasm",
      `${mustBePureKova} must execute 100% in pure_kova_wasm`,
    )
  }
  for (const hostAdapter of [
    "ime_composition",
    "clipboard_transfer",
    "accessibility_virtual_ax",
    "gpu_raster_backend",
  ]) {
    assert.equal(byId.get(hostAdapter)?.execution_owner, "browser_host_pal")
  }
})

test("first-paint <= 550 KiB byte budget, < 5000 ms cold latency budget, and live web/runtime/*.mjs gzip sizes", () => {
  const budget = contract.first_paint_budget
  assert.equal(budget.total_compressed_cap_bytes, 550 * 1024)
  assert.equal(budget.cold_first_frame_cap_ms, 5000)

  const componentSum = budget.byte_components.reduce((acc, c) => acc + c.max_compressed_bytes, 0)
  assert.ok(componentSum <= 550 * 1024, `byte components sum ${componentSum} > 563200`)

  const defaultSum = budget.byte_components.reduce((acc, c) => acc + c.default_mode_bytes, 0)
  assert.equal(defaultSum, budget.default_mode_active_transfer_cap_bytes)
  assert.equal(contract.progressive_font_strategy.default_first_paint_font_bytes, 0)

  const jsLoaderCap = budget.byte_components.find(
    c => c.component_id === "web_pal_js_host_loader",
  ).max_compressed_bytes

  const runtimeDir = join(rootDir, "web/runtime")
  const runtimeMjsFiles = readdirSync(runtimeDir).filter(name => name.endsWith(".mjs")).sort()
  assert.ok(runtimeMjsFiles.length >= 5)

  let shippedRuntimeGzip = 0
  let allRuntimeMjsGzip = 0
  for (const file of runtimeMjsFiles) {
    const gz = gzipSync(readFileSync(join(runtimeDir, file)), {level: 9}).length
    allRuntimeMjsGzip += gz
    if (!file.endsWith(".src.mjs")) shippedRuntimeGzip += gz
  }

  let listedRuntimePlusTransferGzip = 0
  for (const rel of budget.js_runtime_measured_files) {
    listedRuntimePlusTransferGzip += gzipSync(readFileSync(join(rootDir, rel)), {level: 9}).length
  }

  assert.ok(
    shippedRuntimeGzip <= jsLoaderCap,
    `shipped web/runtime/*.mjs gzip (${shippedRuntimeGzip} B) exceeds ${jsLoaderCap} B`,
  )
  assert.ok(
    listedRuntimePlusTransferGzip <= jsLoaderCap,
    `shipped runtime + web_transfer.mjs gzip (${listedRuntimePlusTransferGzip} B) exceeds ${jsLoaderCap} B`,
  )
  assert.ok(
    allRuntimeMjsGzip <= jsLoaderCap,
    `all web/runtime/*.mjs gzip (${allRuntimeMjsGzip} B) exceeds ${jsLoaderCap} B`,
  )

  const requiredPhases = [
    "fetch",
    "wasm_compile_instantiate",
    "font_bootstrap",
    "first_layout_and_tape",
    "first_gpu_present",
  ]
  const slow4g = budget.target_profiles.find(p => p.profile_id === "slow_4g_cold_gate")
  assert.ok(slow4g?.is_hard_ci_gate)
  const slow4gTotal = requiredPhases.reduce((acc, phase) => {
    assert.ok(Number.isInteger(slow4g.phases[phase]) && slow4g.phases[phase] > 0)
    return acc + slow4g.phases[phase]
  }, 0)
  assert.ok(slow4gTotal < 5000, `Slow 4G cold first-frame sum ${slow4gTotal} ms must be < 5000 ms`)
})
