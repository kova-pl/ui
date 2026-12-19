// KOVA_CHROMIUM=/path/to/chromium node --test tests/wasm/test_hybrid_browser.mjs
import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import { readFile } from 'node:fs/promises'
import test from 'node:test'

const executablePath = process.env.KOVA_CHROMIUM
test('native input over Canvas, capture, scrolling, context menu and teardown', {
    skip: executablePath ? false : 'set KOVA_CHROMIUM and install Playwright',
    timeout: 30000,
}, async t => {
    const { chromium } = createRequire(import.meta.url)('playwright')
    const browser = await chromium.launch({ executablePath })
    t.after(() => browser.close())
    const page = await browser.newPage({ viewport: { width: 480, height: 280 }, deviceScaleFactor: 2 })
    const errors = []
    page.on('pageerror', error => errors.push(error.message))
    await page.setContent(`
        <style>
            body {margin:24px;font:16px system-ui;color:#16324a}
            section {position:relative;isolation:isolate;width:420px;height:148px;background:#edf4fa}
            [data-kova-wgsl] {position:absolute;inset:0;pointer-events:none;z-index:-1}
            input {position:absolute;top:10px;right:12px;width:88px}
            button {margin-top:12px}
        </style>
        <h3>Request duration</h3>
        <section>
          <canvas data-kova-wgsl="fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.0, 1.0); }"
              data-kova-uniforms="" aria-hidden="true"></canvas>
          <canvas data-kova-canvas-2d role="img" aria-label="Three requests" width="420" height="148"></canvas>
          <input aria-label="Threshold" value="50">
        </section>
        <button hidden>Reset zoom</button>`)
    const script = async name => {
        const src = await readFile(new URL('../../web/runtime/kova-ui-' + name + '.mjs', import.meta.url))
        return 'data:text/javascript;base64,' + src.toString('base64')
    }
    await page.evaluate(async ([shader, input]) => {
        await import(shader)
        const { bindCanvasInput } = await import(input)
        const canvas = document.querySelector('[data-kova-canvas-2d]')
        const ctx = canvas.getContext('2d')
        ctx.fillStyle = '#16706e'
        ;[42, 68, 100].forEach((v, i) => ctx.fillRect(24 + 94*i, 134-v, 72, v))
        const button = document.querySelector('button')
        button.onclick = () => { button.hidden = true }
        window.events = []
        canvas.addEventListener("wheel", event => { window.nativeDelta = event.deltaY })
        const old = bindCanvasInput(canvas, () => { throw Error('stale handler') })
        window.dispose = bindCanvasInput(canvas, event => {
            window.events.push(event)
            if (event.type === 'contextmenu') button.hidden = false
            return event.button !== 2 || event.type === 'contextmenu'
        })
        old()
    }, [await script('shader'), await script('input')])
    const editor = page.getByRole('textbox', { name: 'Threshold' })
    await editor.click()
    await editor.fill('75')
    assert.equal(await editor.inputValue(), '75')
    assert.equal(await page.evaluate(() => events.length), 0)
    const chart = page.getByRole('img', { name: 'Three requests' })
    const { x, y } = await chart.boundingBox()
    await page.mouse.move(x + 30, y + 110)
    await page.mouse.down()
    await page.mouse.move(x + 358, y + 20)
    await page.mouse.up()
    await page.mouse.move(x + 30, y + 110)
    await page.mouse.wheel(0, 64)
    await page.waitForFunction(() => events.some(e => e.type === 'wheel'))
    await page.mouse.click(x + 30, y + 110, { button: 'right' })
    const reset = page.getByRole('button', { name: 'Reset zoom' })
    await reset.waitFor()
    const log = await page.evaluate(() => events)
    assert.equal(log.find(e => e.type === 'pointerdown').x, 30)
    assert.equal(log.find(e => e.type === 'pointerup').x, 358)
    assert.ok(log.find(e => e.type === 'wheel').deltaY > 0)
    assert.equal(log.find(e => e.type === 'wheel').deltaY, await page.evaluate(() => window.nativeDelta))
    const image = await page.screenshot({ path: process.env.KOVA_HYBRID_SCREENSHOT })
    assert.ok(image.length > 1000)
    await reset.click()
    await page.evaluate(() => { dispose(); dispose(); events.length = 0 })
    await chart.click()
    assert.deepEqual(await page.evaluate(() => events), [])
    assert.deepEqual(errors, [])
})
