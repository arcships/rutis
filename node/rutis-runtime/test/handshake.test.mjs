import { test } from 'node:test'
import assert from 'node:assert/strict'
import { localChild } from './local.mjs'
import { spawnSync } from 'node:child_process'
import { fileURLToPath } from 'node:url'
import { WebSocketServer } from 'ws'
import { Process } from '../src/client.mjs'
import { frame } from '../src/channel/unix.mjs'
import { decode } from '../src/codec.mjs'
import { Session } from '../src/session.mjs'
import { fakeHost } from './fixtures/fake-host.mjs'
import { within } from './support.mjs'

const runner = fileURLToPath(new URL('../src/runner.mjs', import.meta.url))
const conformance = fileURLToPath(new URL('./fixtures/conformance-events.mjs', import.meta.url))

// A local channel greets as `--id`, declaring `runtime`: an inherited
// socket (`fd:3` on Unix, local pipe on Windows, no `--peer`, rutis greets as
// `main`) and a socket path (the fake host's, with `--peer host`).
test('a local channel greets as its --id', async () => {
  const [child, socket] = await localChild(runner, ['--id', 'weather', conformance])
  let stderr = ''
  child.stderr.on('data', chunk => { stderr += chunk })
  const exited = new Promise(resolve => child.once('exit', resolve))
  const session = new Session({
    send: text => channel.send(text),
    pump: () => { throw new Error('no synchronous calls') },
    dispatch: () => undefined,
    endpoint: { local: 'main', expected: 'weather' },
  })
  const channel = frame(socket, {
    message: text => session.receive(decode(text)),
    closed: () => session.close(new Error('the runtime disconnected')),
  })
  try {
    session.start()
    await within(`the handshake (${stderr})`, session.ready)
    assert.equal(session.greeting.endpoint, 'weather')
    assert.ok(session.greeting.capabilities.includes('runtime'))
  } finally {
    channel.end()
    await within('the runtime to stop', exited)
  }

  const host = await fakeHost([process.execPath, runner, conformance])
  try {
    await within('the handshake', host.ready)
    assert.equal(host.session.greeting.endpoint, 'rt')
  } finally {
    await host.end()
  }
})

test('a local channel without --id is refused', () => {
  for (const channel of ['fd:3', '/tmp/rutis.sock']) {
    const ran = spawnSync(process.execPath, [runner, channel, conformance], { encoding: 'utf8', timeout: 30_000 })
    assert.equal(ran.status, 1)
    assert.equal(ran.stderr, `a local channel needs --id <endpoint>: ${channel}; a host older than rutis 0.19 started this runtime: upgrade the host\n`)
  }
})

// The far end greets the moment it accepts, so its hello can arrive in the
// same read as the upgrade: this side still says hello before anything else.
test('a dialer greets first even when the far end greets at once', async () => {
  for (let round = 0; round < 20; round++) {
    const server = new WebSocketServer({ host: '127.0.0.1', port: 0, handleProtocols: protocols => [...protocols][0] })
    let peer
    try {
      await new Promise(resolve => server.once('listening', resolve))
      const first = new Promise(resolve => server.once('connection', socket => {
        socket.send(JSON.stringify({ op: 'hello', version: 5, endpoint: 'far', implementation: { name: 'test', version: '0' }, capabilities: [] }))
        socket.once('message', data => resolve(JSON.parse(data.toString())))
      }))
      peer = await Process.connect(`ws://127.0.0.1:${server.address().port}/rutis`, () => undefined, undefined, { local: 'near' })
      peer.callAsync('x', 'y', []).catch(() => {})
      assert.equal((await within('the first message', first)).op, 'hello', `round ${round}`)
    } finally {
      // The far end goes; the session ends with it.
      for (const client of server.clients) client.terminate()
      await peer?.closed()
      await new Promise(resolve => server.close(resolve))
    }
  }
})
