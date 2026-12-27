// Offscreen RTP2 decoding is loaded only when GPU readback is requested.
const OP_BEGIN_PATH = 0, OP_RECT = 7, OP_ROUNDED_RECT = 8
const OP_SAVE = 10, OP_RESTORE = 11, OP_FILL_COLOR = 16, OP_STROKE_COLOR = 17
const OP_STROKE_WIDTH = 18, OP_CLIP = 23, OP_FILL = 24, OP_STROKE = 25

function decodeOffscreenRtp2Tape(bytes) {
  const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes)
  if (u8.byteLength < 8) return null
  const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength)
  if (dv.getUint32(0, true) !== 0x52545032) return null
  const count = dv.getUint32(4, true)
  let pos = 8, clips = 0, opacities = 0, transforms = 0
  const ops = [], need = n => pos + n <= u8.byteLength
  const f32 = () => {
    if (!need(4)) throw new RangeError()
    const value = dv.getFloat32(pos, true); pos += 4
    if (!Number.isFinite(value)) throw new RangeError()
    return value
  }
  try {
    for (let i = 0; i < count; i++) {
      if (!need(4)) return null
      const opcode = dv.getUint32(pos, true)
      if (opcode === 1) {
        const x = (pos += 4, f32()), y = f32(), width = f32(), height = f32(), cornerRadius = f32()
        if (width < 0 || height < 0 || cornerRadius < 0) return null
        clips++; ops.push({ type: 'PushClip', x, y, width, height, cornerRadius })
      } else if (opcode === 2) {
        if (clips-- <= 0) return null
        pos += 4; ops.push({ type: 'PopClip' })
      } else if (opcode === 3 || opcode === 4) {
        pos += 4
        const x = f32(), y = f32(), width = f32(), height = f32()
        if (!need(4)) return null
        const colorRgba = dv.getUint32(pos, true); pos += 4
        const tail = f32(), cornerRadius = opcode === 4 ? f32() : tail
        if (width < 0 || height < 0 || tail < 0 || cornerRadius < 0) return null
        ops.push(opcode === 3
          ? { type: 'FillRect', x, y, width, height, colorRgba, cornerRadius }
          : { type: 'StrokeRect', x, y, width, height, colorRgba, strokeWidth: tail, cornerRadius })
      } else if (opcode === 5) {
        return null
      } else if (opcode === 6) {
        pos += 4; const opacity = f32()
        if (opacity < 0 || opacity > 1) return null
        opacities++; ops.push({ type: 'PushOpacity', opacity })
      } else if (opcode === 7) {
        if (opacities-- <= 0) return null
        pos += 4; ops.push({ type: 'PopOpacity' })
      } else if (opcode === 8) {
        pos += 4
        const translateX = f32(), translateY = f32(), scaleX = f32(), scaleY = f32()
        transforms++; ops.push({ type: 'PushTransform', translateX, translateY, scaleX, scaleY })
      } else if (opcode === 9) {
        if (transforms-- <= 0) return null
        pos += 4; ops.push({ type: 'PopTransform' })
      } else return null
    }
  } catch { return null }
  return pos === u8.byteLength && clips === 0 && opacities === 0 && transforms === 0 ? ops : null
}

export function decodeOffscreenRtp2(bytes) {
  let frame
  try { frame = decodeOffscreenRtp2Tape(bytes) } catch { return null }
  if (!frame) return null
  const ops = []
  const emit = (opcode, args = []) => {
    for (let i = 0; i < args.length; i++) {
      if (!Number.isFinite(Math.fround(args[i]))) return false
    }
    ops.push({ opcode, argc: args.length, animMask: 0, flags: 0, args: new Float32Array(args) })
    return true
  }
  const color = (rgba, opacity) => [
    ((rgba >>> 24) & 255) / 255,
    ((rgba >>> 16) & 255) / 255,
    ((rgba >>> 8) & 255) / 255,
    ((rgba & 255) / 255) * opacity,
  ]
  const transformRect = (t, x, y, w, h, r) => {
    let tx = t[0] + x * t[2], ty = t[1] + y * t[3]
    let tw = w * t[2], th = h * t[3]
    if (tw < 0) { tx += tw; tw = -tw }
    if (th < 0) { ty += th; th = -th }
    const tr = r * Math.min(Math.abs(t[2]), Math.abs(t[3]))
    return tr ? [tx, ty, tw, th, tr] : [tx, ty, tw, th]
  }
  const transforms = [[0, 0, 1, 1]]
  const opacities = [1]
  for (const op of frame) {
    switch (op.type) {
      case 'PushClip': {
        const rect = transformRect(transforms[transforms.length - 1], op.x, op.y, op.width, op.height, op.cornerRadius)
        emit(OP_SAVE)
        emit(OP_BEGIN_PATH)
        if (!emit(rect.length === 5 ? OP_ROUNDED_RECT : OP_RECT, rect)) return null
        emit(OP_CLIP)
        break
      }
      case 'PopClip': emit(OP_RESTORE); break
      case 'PushOpacity':
        opacities.push(opacities[opacities.length - 1] * op.opacity)
        break
      case 'PopOpacity':
        if (opacities.length <= 1) return null
        opacities.pop()
        break
      case 'PushTransform': {
        const prev = transforms[transforms.length - 1]
        const next = [
          prev[0] + op.translateX * prev[2],
          prev[1] + op.translateY * prev[3],
          prev[2] * op.scaleX,
          prev[3] * op.scaleY,
        ]
        if (!next.every(v => Number.isFinite(Math.fround(v)))) return null
        transforms.push(next)
        break
      }
      case 'PopTransform':
        if (transforms.length <= 1) return null
        transforms.pop()
        break
      case 'FillRect':
      case 'StrokeRect': {
        const t = transforms[transforms.length - 1]
        const rect = transformRect(t, op.x, op.y, op.width, op.height, op.cornerRadius)
        emit(OP_BEGIN_PATH)
        if (!emit(rect.length === 5 ? OP_ROUNDED_RECT : OP_RECT, rect)) return null
        if (op.type === 'FillRect') {
          if (!emit(OP_FILL_COLOR, color(op.colorRgba, opacities[opacities.length - 1]))) return null
          emit(OP_FILL)
        } else {
          if (!emit(OP_STROKE_COLOR, color(op.colorRgba, opacities[opacities.length - 1]))) return null
          if (!emit(OP_STROKE_WIDTH, [op.strokeWidth * Math.min(Math.abs(t[2]), Math.abs(t[3]))])) return null
          emit(OP_STROKE)
        }
        break
      }
      default: return null
    }
  }
  return opacities.length === 1 && transforms.length === 1 ? ops : null
}
