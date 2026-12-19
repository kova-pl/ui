import test from 'node:test';
import assert from 'node:assert/strict';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '../..');
const RUNTIME_DIR = path.join(REPO_ROOT, 'web/runtime');

const bootSrc = await import(pathToFileURL(path.join(RUNTIME_DIR, 'kova-ui-boot.src.mjs')).href);
const bootMin = await import(pathToFileURL(path.join(RUNTIME_DIR, 'kova-ui-boot.mjs')).href);

const VARIANTS = [
  ['source (kova-ui-boot.src.mjs)', bootSrc],
  ['minified (kova-ui-boot.mjs)', bootMin],
];

function extractTitleInner(html) {
  const m = html.match(/<title>([\s\S]*?)<\/title>/);
  assert.ok(m, 'expected <title>...</title> in rendered HTML');
  return m[1];
}

function extractLinkHref(html, rel) {
  const re =
    rel === 'preload'
      ? /<link rel="preload" as="fetch" type="application\/wasm" href="([^"]*)" crossorigin>/
      : /<link rel="modulepreload" href="([^"]*)">/;
  const m = html.match(re);
  assert.ok(m, `expected <link rel="${rel}"> in rendered HTML`);
  return m[1];
}

function parseBootModuleScript(html) {
  const closeMatches = html.match(/<\/script>/gi) ?? [];
  assert.equal(closeMatches.length, 1, 'HTML shell must contain exactly one </script> closing tag');

  const scriptMatch = html.match(/<script type="module">([\s\S]*?)<\/script>/);
  assert.ok(scriptMatch, 'expected <script type="module">...</script> in rendered HTML');
  const scriptBody = scriptMatch[1];

  const stmtMatch = scriptBody.match(
    /^import\{bootWebDrawn\}from("(?:[^"\\]|\\.)*");bootWebDrawn\((\{wasmUrl:"(?:[^"\\]|\\.)*"(?:,dataUrl:"(?:[^"\\]|\\.)*")?\})\);$/
  );
  assert.ok(stmtMatch, `unexpected boot module script syntax: ${scriptBody}`);

  const runtimeSpec = JSON.parse(stmtMatch[1]);
  const bootConfig = new Function(`return (${stmtMatch[2]});`)();
  return { scriptBody, runtimeSpec, bootConfig };
}

test('source and minified boot modules produce identical HTML output across edge cases', () => {
  const cases = [
    {
      title: 'Kova & UI <App> "v1" \'beta\'',
      wasmFile: './app.wasm?v=1&mode=fast&x=a\\b',
      runtimeFile: './rt.mjs?rev=2&fmt=esm',
      dataUrl: 'https://api.example.com/boot?a=1&b=2&c=x\\y',
      theme: 'dark',
    },
    {
      title: '</title><script>alert(1)</script>',
      wasmFile: './w"\\\'</script>\n\r\t\b\f\x00\x1f\u2028\u2029.wasm',
      runtimeFile: './r"\\\'</script><!--\n\t\x00\u2028.mjs',
      dataUrl: '/api/data?q="a\\b"&end=</script>&ctl=\n\r\t\x00\x0b\u2028\u2029',
      theme: 'light',
    },
    {
      title: 'Minimal Shell',
      wasmFile: './app.deadbeef1234.wasm',
      runtimeFile: './runtime.cafebabe5678.mjs',
    },
  ];

  for (const opts of cases) {
    assert.equal(
      bootSrc.renderWebDrawnHtml(opts),
      bootMin.renderWebDrawnHtml(opts),
      `source and minified renderWebDrawnHtml diverged for title=${JSON.stringify(opts.title)}`
    );
  }
});

for (const [label, mod] of VARIANTS) {
  test(`[${label}] title uses HTML text encoding and blocks </title> breakout`, () => {
    const html = mod.renderWebDrawnHtml({
      title: 'Kova & UI <App> "v1" \'beta\' </title><script>alert(1)</script>',
      wasmFile: './app.wasm',
      runtimeFile: './rt.mjs',
    });

    assert.equal(
      extractTitleInner(html),
      'Kova &amp; UI &lt;App&gt; "v1" \'beta\' &lt;/title&gt;&lt;script&gt;alert(1)&lt;/script&gt;'
    );
    const { runtimeSpec, bootConfig } = parseBootModuleScript(html);
    assert.equal(runtimeSpec, './rt.mjs');
    assert.deepEqual(bootConfig, { wasmUrl: './app.wasm' });
  });

  test(`[${label}] preload/modulepreload use HTML attribute encoding while JS boot config preserves raw & query URLs`, () => {
    const wasmFile = './app.wasm?v=1&sig=a\\b&q="x"\'y\'';
    const runtimeFile = './runtime.mjs?rev=2&fmt=esm&tag=<v>';
    const dataUrl = 'https://api.example.com/v1/boot?tenant=acme&tab=home&filter=a&b=2&dir=c\\d';

    const html = mod.renderWebDrawnHtml({
      title: 'Query URL Shell',
      wasmFile,
      runtimeFile,
      dataUrl,
    });

    assert.equal(
      extractLinkHref(html, 'preload'),
      './app.wasm?v=1&amp;sig=a\\b&amp;q=&quot;x&quot;&#39;y&#39;'
    );
    assert.equal(
      extractLinkHref(html, 'modulepreload'),
      './runtime.mjs?rev=2&amp;fmt=esm&amp;tag=&lt;v&gt;'
    );

    const { scriptBody, runtimeSpec, bootConfig } = parseBootModuleScript(html);
    assert.ok(!scriptBody.includes('&amp;'), 'JS boot config must never contain HTML entity &amp;');
    assert.ok(!scriptBody.includes('&quot;'), 'JS boot config must never contain HTML entity &quot;');
    assert.ok(!scriptBody.includes('&#39;'), 'JS boot config must never contain HTML entity &#39;');
    assert.equal(runtimeSpec, runtimeFile);
    assert.deepEqual(bootConfig, { wasmUrl: wasmFile, dataUrl });
  });

  test(`[${label}] quotes, backslashes, control chars, Unicode line separators, and </script> round-trip losslessly`, () => {
    const wasmFile = './w"\\\'</script>\n\r\t\b\f\x00\x0b\x1f\u2028\u2029.wasm';
    const runtimeFile = './r"\\\'</script><!--\n\r\t\x00\u2028\u2029.mjs';
    const dataUrl = '/api/boot?q="a\\b"&next=</script><script>x=1</script>&ctl=\n\r\t\b\f\x00\x0b\x1f\u2028\u2029&tail=1';

    const html = mod.renderWebDrawnHtml({
      title: 'Control & Breakout Test',
      wasmFile,
      runtimeFile,
      dataUrl,
    });

    const { scriptBody, runtimeSpec, bootConfig } = parseBootModuleScript(html);
    assert.ok(!scriptBody.includes('<'), 'inline JS strings must escape < to protect script boundary');
    assert.ok(!scriptBody.includes('>'), 'inline JS strings must escape > to protect script boundary');
    assert.ok(!scriptBody.includes('\u2028'), 'inline JS strings must escape U+2028');
    assert.ok(!scriptBody.includes('\u2029'), 'inline JS strings must escape U+2029');
    assert.equal(runtimeSpec, runtimeFile);
    assert.deepEqual(bootConfig, { wasmUrl: wasmFile, dataUrl });
  });

  test(`[${label}] normal page preserves < 8192 B budget, preload structure, skeleton, themes, and 0 default fonts`, () => {
    const darkHtml = mod.renderWebDrawnHtml({
      title: 'Kova Workbench',
      wasmFile: './app.deadbeef1234.wasm',
      runtimeFile: './runtime.cafebabe5678.mjs',
      dataUrl: '/api/bootstrap.json?a=1&b=2',
      theme: 'dark',
    });
    assert.ok(Buffer.byteLength(darkHtml, 'utf8') < 8192, 'dark shell must stay < 8192 bytes');
    assert.equal(extractLinkHref(darkHtml, 'preload'), './app.deadbeef1234.wasm');
    assert.equal(extractLinkHref(darkHtml, 'modulepreload'), './runtime.cafebabe5678.mjs');
    assert.match(darkHtml, /background:#0b0d10/);
    assert.match(darkHtml, /id="kova-skeleton"/);
    assert.match(darkHtml, /id="kova-canvas"/);
    assert.doesNotMatch(darkHtml, /@font-face|\.woff2?|\.ttf|\.otf/i);

    const parsedDark = parseBootModuleScript(darkHtml);
    assert.equal(parsedDark.runtimeSpec, './runtime.cafebabe5678.mjs');
    assert.deepEqual(parsedDark.bootConfig, {
      wasmUrl: './app.deadbeef1234.wasm',
      dataUrl: '/api/bootstrap.json?a=1&b=2',
    });

    const lightHtml = mod.renderWebDrawnHtml({
      title: 'Kova Light',
      wasmFile: './app.deadbeef1234.wasm',
      runtimeFile: './runtime.cafebabe5678.mjs',
      theme: 'light',
    });
    assert.ok(Buffer.byteLength(lightHtml, 'utf8') < 8192, 'light shell must stay < 8192 bytes');
    assert.match(lightHtml, /background:#f8fafc/);
    const parsedLight = parseBootModuleScript(lightHtml);
    assert.deepEqual(parsedLight.bootConfig, { wasmUrl: './app.deadbeef1234.wasm' });
    assert.equal('dataUrl' in parsedLight.bootConfig, false);
  });
}
