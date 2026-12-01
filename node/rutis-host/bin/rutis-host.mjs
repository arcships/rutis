#!/usr/bin/env node
// Runs the rutis-host binary of this platform's package, with the Node
// runtime installed next to it (@arcships/rutis-runtime) as the fallback for
// projects that have none of their own.
import { spawn } from 'node:child_process'
import { createRequire } from 'node:module'
import { Socket } from 'node:net'
import { constants } from 'node:os'
import { dirname } from 'node:path'

const require = createRequire(import.meta.url)
const platform = `${process.platform}-${process.arch}`
let binary
try {
  binary = require.resolve(`@arcships/rutis-host-${platform}/bin/rutis-host${process.platform === 'win32' ? '.exe' : ''}`)
} catch {
  process.stderr.write(`rutis-host: no binary for ${platform} (Linux and macOS on x64 and arm64, and Windows on x64, are supported)\n`)
  process.exit(1)
}
const env = { ...process.env }
if (!env.RUTIS_NODE_RUNTIME) {
  try { env.RUTIS_NODE_RUNTIME = dirname(require.resolve('@arcships/rutis-runtime/package.json')) } catch {}
}
const args = process.argv.slice(2)
// `rutis-host test <plugin> --channel fd:<n>`: a test tool (Go, Swift,
// Kotlin) hands its runtime's channel over as an inherited descriptor;
// passed on at the same number, as it would reach rutis-host itself.
const stdio = ['inherit', 'inherit', 'inherit']
const handed = /^fd:(\d+)$/.exec(args[args.indexOf('--channel') + 1] ?? '')
if (args.includes('--channel') && handed) {
  const fd = Number(handed[1])
  while (stdio.length < fd) stdio.push('ignore')
  stdio[fd] = fd
}
// The Unix host receives terminal signals directly. A service manager may
// also signal just this PID. Give supervised commands a separate, ordered
// stream for TERM notifications so a group TERM can be recognized on both
// paths. Leave numbered descriptors handed in by test drivers in place.
const unix = process.platform !== 'win32'
const supervise = unix && ['run', 'dev', 'test'].includes(args[0])
// npm uses the same signal forwarder for exec, run and lifecycle scripts.
const viaNpm = supervise && env.npm_command && env.npm_lifecycle_event
const npmGroup = viaNpm && require.resolve(`@arcships/rutis-host-${platform}/bin/npm-signal-group.node`)
delete env.RUTIS_LAUNCHER_TERM_FD
let termFd
if (supervise) {
  termFd = stdio.length
  env.RUTIS_LAUNCHER_TERM_FD = String(termFd)
  stdio.push('pipe')
}
const shared = unix ? ['SIGINT', 'SIGHUP'] : ['SIGINT', 'SIGBREAK', 'SIGHUP']
let child
let npmForwarder
for (const signal of shared) process.on(signal, () => {})
if (unix) {
  process.on('SIGUSR1', () => child?.kill('SIGUSR1'))
  process.on('SIGTERM', () => {
    if (supervise) child?.stdio[termFd]?.write('T')
    else child?.kill('SIGTERM')
  })
}
child = spawn(binary, args, { stdio, env })
if (npmGroup) {
  // The host keeps the original terminal group. Only the npm forwarder moves.
  try {
    npmForwarder = require(npmGroup)
    const notifications = new Socket({ fd: npmForwarder.fd, readable: true, writable: false })
    notifications.pipe(child.stdio[termFd])
  } catch (error) {
    child.kill('SIGTERM')
    throw error
  }
}
if (supervise) child.stdio[termFd].on('error', error => {
  if (error.code !== 'EPIPE' && error.code !== 'ECONNRESET') throw error
})
child.on('exit', (code, signal) => {
  npmForwarder?.restore()
  if (signal === 'SIGUSR1') {
    // Ended by it (a command that does not read it): Node's own SIGUSR1
    // would open its debugger instead of ending, so end as a shell says.
    process.exit(128 + constants.signals.SIGUSR1)
  } else if (signal) {
    // End the same way, which a listener would otherwise catch.
    process.removeAllListeners(signal)
    process.kill(process.pid, signal)
  } else process.exit(code ?? 1)
})
