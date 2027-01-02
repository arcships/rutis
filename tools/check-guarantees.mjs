#!/usr/bin/env node
// Check the promise register (docs/guarantees.md, .en.md) against the
// tests (#1372, #1552):
//
// - every row has the registered category and status;
// - every test a row's "verification" column lists is there: its file, and
//   the function or test named (`path::fn`, `path::Class::test`, `::fn`
//   after a path, `path` (`test name`, …), Swift `Type.method`, Kotlin
//   `Type.method`);
// - every file a row lists carries a `guarantee:` marker naming the row;
// - both languages list the same rows, with the same level and status.
//
// Non-core `guarantee:` comments left in tests are ignored so shrinking or
// refactoring non-core tests is never blocked by this register.
//
//   node tools/check-guarantees.mjs            the problems, exit 1 if any
//   node tools/check-guarantees.mjs --counts   also the status counts
//   node tools/check-guarantees.mjs --write    regenerate totals and the candidate bindings
//   node tools/check-guarantees.mjs --self-test verify CRLF, LF and negative cases
import { execFileSync } from 'node:child_process'
import { existsSync, readFileSync, writeFileSync } from 'node:fs'

const root = new URL('../', import.meta.url)
const read = path => readFileSync(new URL(path, root), 'utf8')
const exists = path => existsSync(new URL(path, root))

// The rows of one register: id → { level, status, verification, line }.
function rows(file, problems, source) {
  const found = new Map()
  let header = null
  source.split(/\r?\n/).forEach((line, index) => {
    // A line inside a table that is not a row: a row broken in two.
    if (header && line.trim() && !line.startsWith('|')) { problems.push(`${file}:${index + 1}: a table row broken across lines`); return }
    if (!line.startsWith('|')) { header = null; return }
    const cells = line.slice(1, -1).split(/(?<!\\)\|/).map(cell => cell.trim())
    if (['编号', 'ID', 'Id', 'Number', '保证', 'Guarantee'].includes(cells[0])) { header = cells; return }
    if (!header || /^-+$/.test(cells[0])) return
    const id = /^`([^`]+)`$/.exec(cells[0])?.[1]
    if (!id || !line.endsWith('|') || cells.length !== header.length) { problems.push(`${file}:${index + 1}: malformed row`); return }
    if (found.has(id)) problems.push(`${file}:${index + 1}: duplicate row ${id}`)
    const at = name => cells[header.findIndex(cell => name.includes(cell))]
    found.set(id, {
      level: at(['级别', 'Level', '类别', 'Kind']),
      status: at(['状态', 'Status']),
      verification: at(['验证', 'Verification', 'Verified by', 'Evidence', '证据']),
      line: index + 1,
    })
  })
  return found
}

// Where a path of the register is: relative to crates/, or to the root.
// (`rutis-e2e/` is the e2e crate, at tests/e2e.)
const ROOTS = ['crates/', 'node/', 'bun/', 'python/', 'go/', 'swift/', 'kotlin/', 'tests/', 'tools/', 'specs/', 'docs/', 'examples/', 'fuzz/', '.github/']
function located(path) {
  if (path.startsWith('rutis-e2e/')) return `tests/e2e/${path.slice('rutis-e2e/'.length)}`
  if (ROOTS.some(prefix => path.startsWith(prefix))) return path
  return `crates/${path}`
}

// Whether `file` defines the test `name`.
function defines(file, name) {
  const text = read(file)
  // `Class::test` / `module::tests::test`: the last part is the test.
  const last = name.split('::').at(-1)
  const plain = last.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
  return new RegExp(`\\b(fn|def|func|fun|async fn|async def|class|mod)\\s+${plain}\\b`).test(text)
    || text.includes(`'${last.replaceAll("'", "\\'")}'`) || text.includes(`"${last}"`) || text.includes(`\`${last}\``)
    || new RegExp(`\\b${plain}\\b`).test(text) && /\.(swift|kt)$/.test(file)
}

// The tests a verification cell lists: [{ file, name? }].
function tests(cell) {
  const listed = []
  let file = null
  const text = cell ?? ''
  // `path::a::b`, `::b`, `path`, then (`name`, `name`) after a path.
  const token = /\b(Swift|Kotlin)\s+`([^`/]+)`|`([^`]+)`|（([^）]*)）|\(([^)]*)\)/g
  let match
  while ((match = token.exec(text))) {
    if (match[1]) {
      const [type, ...method] = match[2].split('.')
      listed.push({ language: match[1], type, name: method.join('.') })
      continue
    }
    const group = match[4] ?? match[5]
    if (group !== undefined) {
      if (!file || !/\.(mjs|ts|js)$/.test(file)) continue
      for (const name of group.matchAll(/`([^`]+)`/g)) listed.push({ file, name: name[1] })
      continue
    }
    const code = match[3]
    if (code.startsWith('::')) {
      if (file) listed.push({ file, name: code.slice(2) })
      continue
    }
    const [path, ...rest] = code.split('::')
    if (!/\.(rs|mjs|ts|js|py|go|swift|kt)$/.test(path) || path.includes(' ')) continue
    file = located(path)
    listed.push(rest.length ? { file, name: rest.join('::') } : { file })
  }
  return listed
}

// Every `guarantee:` marker outside docs/: { file, line, ids }.
function markers() {
  const out = execFileSync('git', ['grep', '-n', '-I', 'guarantee:', '--', '.', ':!docs', ':!tools/check-guarantees.mjs'], { cwd: root, encoding: 'utf8' })
  // Prose that mentions the word (`` `guarantee:` ``) is not a marker.
  return out.split(/\r?\n/).filter(line => line && !line.includes('`guarantee:`')).map(line => {
    const [, file, number, text] = /^(.+?):(\d+):([\s\S]*)$/.exec(line)
    const after = text.slice(text.indexOf('guarantee:') + 'guarantee:'.length)
    const ids = [...after.matchAll(/(?:^|[\s,(、])((?:core|boundary|events|instance|bridge|host|dsh|sdk|loader|swift|kotlin|go|node|python|bun)\/[A-Za-z0-9.*_-]+)/g)].map(m => m[1].replace(/[.,;:]+$/, ''))
    return { file, line: Number(number), ids }
  })
}

const registry = JSON.parse(read('docs/guarantees.json'))
const labels = new Map([['verified', '已验证'], ['partly verified', '部分验证'], ['not verified', '未验证']])
const expected = new Map()
const problems = []
for (const kind of ['core', 'sdk']) {
  for (const entry of registry[kind]) {
    const { id, status, tests } = entry
    if (expected.has(id) || !id?.includes('/') || id.startsWith('sdk/') !== (kind === 'sdk')) problems.push('duplicate or misplaced ID ' + id)
    if (!labels.has(status)) problems.push(id + ' unknown status ' + status)
    if (!Array.isArray(tests) || !tests.length || new Set(tests).size !== tests.length) problems.push(id + ' needs distinct CTest cases')
    for (const test of tests ?? []) if (!registry.suites[test]) problems.push(id + ' missing CTest case ' + test)
    expected.set(id, { ...entry, kind })
  }
}
for (const [test, suite] of Object.entries(registry.suites)) {
  if (!suite.source.startsWith('cpp/tests/') || !exists(suite.source)) problems.push(test + ' missing ' + suite.source)
  if (![...expected.values()].some(row => row.tests.includes(test))) problems.push(test + ' unreferenced suite')
}

function generatedCounts(english) {
  return ['core', 'sdk'].map(kind => {
    const values = registry[kind]
    const [yes, part, no] = Array.from(labels.keys(), status => values.filter(x => x.status === status).length)
    if (english) return '- **' + values.length + '** ' + (kind === 'core' ? 'core' : 'SDK') + ' promises (' + yes + ' verified, ' + part + ' partly verified, ' + no + ' unverified).'
    return '- ' + (kind === 'core' ? '核心' : 'SDK') + '承诺共 **' + values.length + ' 条**（已验证 ' + yes + '、部分验证 ' + part + '、未验证 ' + no + '）。'
  }).join('\n')
}

function compare(file, content, problems) {
  const english = file.endsWith('.en.md')
  const found = rows(file, problems, content)
  if (Array.from(found.keys()).join('\n') !== Array.from(expected.keys()).join('\n')) {
    problems.push(file + ' rows or order differ from docs/guarantees.json')
  }
  for (const [id, { kind, status }] of expected) {
    const row = found.get(id)
    if (!row) { problems.push(file + ' missing ' + id); continue }
    const level = kind === 'core' ? (english ? 'core promise' : '核心承诺') : (english ? 'SDK promise' : 'SDK 承诺')
    const where = file + ':' + row.line + ' ' + id
    if (row.level !== level) problems.push(where + ' expected ' + level)
    const wanted = english ? status : labels.get(status)
    if (row.status !== wanted) problems.push(where + ' expected ' + wanted)
    if (!tests(row.verification).length) problems.push(where + ' has no executable reference')
  }
  for (const [, link] of content.matchAll(/\]\(([^)]+)\)/g)) {
    if (/^https?:\/\//.test(link)) continue
    const path = link.split('#')[0]
    if (path && !exists('docs/' + path)) problems.push(file + ' broken link ' + link)
  }
  return found
}

function verify(file) {
  const raw = read(file)
  const content = raw.replaceAll('\r\n', '\n')
  const region = /<!-- counts -->\n[^]*?\n<!-- end counts -->/
  const generated = '<!-- counts -->\n' + generatedCounts(file.endsWith('.en.md')) + '\n<!-- end counts -->'
  if (!region.test(content)) problems.push(file + ' missing generated counts section')
  const next = content.replace(region, generated)
  if (next !== content) {
    if (process.argv.includes('--write')) writeFileSync(new URL(file, root), raw.includes('\r\n') ? next.replaceAll('\n', '\r\n') : next)
    else problems.push(file + ' stale totals, run node tools/check-guarantees.mjs --write')
  }
  if (process.argv.includes('--self-test')) {
    const first = content.split('\n').find(line => line.startsWith('| ' + String.fromCharCode(96) + 'core/D6'))
    const checks = [
      [content.replaceAll('\n', '\r\n'), false], [content, false],
      [content.replace(first, first + '\n' + first), true],
      [content.replace(first, ''), true],
      [content.replace(first, first + '\n' + first.replace('core/D6', 'core/future')), true],
      [content + '\n[bad](./missing-registry-test.md)', true],
    ]
    for (const [input, invalid] of checks) {
      const errors = []
      compare(file, input, errors)
      if (Boolean(errors.length) !== invalid) throw new Error('negative registry test failed ' + file + ' ' + errors.join(', '))
    }
  }
  return compare(file, content, problems)
}
function bindings(english) {
  const file = english ? 'cpp/bench/guarantees.en.md' : 'cpp/bench/guarantees.md'
  const raw = read(file)
  const content = raw.replaceAll('\r\n', '\n')
  const lines = [english ? '| Promise | Scenario | CTest suites | Review |' : '| 承诺 | 场景 | CTest 测试组 | 复核 |',
    '| --- | --- | --- | --- |']
  const q = String.fromCharCode(96)
  for (const [id, entry] of expected) {
    const links = entry.tests.map(name => {
      const source = registry.suites[name]?.source ?? ''
      return '[' + name + '](../' + source.slice(4) + ')'
    })
    const issue = '[#' + entry.issue + '](https://github.com/arcships/rutis/issues/' + entry.issue + ')'
    const pending = !entry.difference ? '' : entry.approval
      ? ' · [' + (english ? 'approved difference' : '已确认差异') + '](' + entry.approval + ')'
      : (english ? ' · decision pending' : ' · 差异待决')
    lines.push('| ' + q + id + q + ' | ' + (english ? entry.en : entry.zh) + ' | ' + links.join(' · ') + ' | ' + issue + pending + ' |')
  }
  const marker = '<!-- generated from docs/guarantees.json -->'
  if (!content.includes(marker)) { problems.push(file + ' needs a bindings table'); return }
  const next = content.split(marker)[0] + marker + '\n\n' + lines.join('\n') + '\n'
  if (next === content) return
  if (process.argv.includes('--write')) writeFileSync(new URL(file, root), raw.includes('\r\n') ? next.replaceAll('\n', '\r\n') : next)
  else problems.push(file + ' stale bindings, run node tools/check-guarantees.mjs --write')
}
bindings(false)
bindings(true)

const zh = verify('docs/guarantees.md')
const en = verify('docs/guarantees.en.md')

const marked = markers()
const markedIds = new Map()
for (const { file, ids } of marked) for (const id of ids) {
  if (!markedIds.has(id)) markedIds.set(id, new Set())
  markedIds.get(id).add(file)
}

for (const [file, register] of [['docs/guarantees.md', zh], ['docs/guarantees.en.md', en]]) {
  for (const [id, row] of register) {
    for (const test of tests(row.verification)) {
      if (test.language) {
        const files = execFileSync('git', ['ls-files', test.language === 'Swift' ? 'swift' : 'kotlin'], { cwd: root, encoding: 'utf8' }).split(/\r?\n/)
        const home = files.find(path => path.endsWith(`/${test.type}.${test.language === 'Swift' ? 'swift' : 'kt'}`))
        if (!home) problems.push(`${file}:${row.line}: ${id}: ${test.language} ${test.type} not found`)
        else if (test.name && !defines(home, test.name)) problems.push(`${file}:${row.line}: ${id}: ${home} has no ${test.name}`)
        continue
      }
      if (!exists(test.file)) { problems.push(`${file}:${row.line}: ${id}: ${test.file} does not exist`); continue }
      if (test.name && !defines(test.file, test.name)) problems.push(`${file}:${row.line}: ${id}: ${test.file} has no ${test.name}`)
      if (!markedIds.get(id)?.has(test.file)) problems.push(`${file}:${row.line}: ${id}: ${test.file} has no guarantee: ${id} marker${test.name ? ` (${test.name})` : ''}`)
    }
  }
}
const counted = [...new Set(problems)]
for (const line of counted) console.log(line)
console.log(`${registry.core.length} core + ${registry.sdk.length} SDK promises checked: ${counted.length} problems`)

if (process.argv.includes('--counts')) {
  const tally = {}
  for (const [id, row] of zh) {
    const key = `${row.level} / ${row.status}`
    tally[key] = (tally[key] ?? 0) + 1
  }
  console.log(tally)
}
process.exitCode = counted.length ? 1 : 0
