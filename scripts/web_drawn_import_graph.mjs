// Enumerate static ESM dependencies with Node's parser, including re-exports.
import { SourceTextModule } from 'node:vm'
import { readFileSync } from 'node:fs'
import path from 'node:path'

const { directory, roots, inline } = JSON.parse(readFileSync(0, 'utf8'))
const base = path.resolve(directory)
const visited = new Set()
const errors = []
function resolve(spec, parent) {
  if (!spec.startsWith('./') && !spec.startsWith('../') && !spec.startsWith('/')) {
    errors.push(`unsupported module specifier '${spec}' in ${parent}`)
    return null
  }
  const target = spec.startsWith('/') ? path.resolve(base, '.' + spec) : path.resolve(path.dirname(parent), spec)
  if (!target.startsWith(base + path.sep)) {
    errors.push(`module '${spec}' escapes bundle in ${parent}`)
    return null
  }
  return target
}
function parse(source, parent) {
  try {
    const mod = new SourceTextModule(source, { identifier: parent })
    for (const spec of mod.dependencySpecifiers) {
      const target = resolve(spec, parent)
      if (target) visit(target)
    }
  } catch (e) { errors.push(`cannot parse module ${parent}: ${e.message}`) }
}
function visit(file) {
  if (visited.has(file)) return
  visited.add(file)
  try { parse(readFileSync(file, 'utf8'), file) }
  catch (e) { errors.push(`missing module ${file}: ${e.message}`) }
}
for (const root of roots) {
  const file = resolve(root.startsWith('.') || root.startsWith('/') ? root : './' + root, path.join(base, 'index.html'))
  if (file) visit(file)
}
for (const source of inline) parse(source, path.join(base, 'index.html'))
process.stdout.write(JSON.stringify({ files: [...visited].map(file => path.relative(base, file)), errors }))
