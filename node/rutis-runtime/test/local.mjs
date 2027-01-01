import { randomUUID } from 'node:crypto'
import { createServer } from 'node:net'
import { once } from 'node:events'
import { spawn } from 'node:child_process'
import { within } from './support.mjs'

// node:net expects a named pipe on Windows, a filesystem socket on Unix.
export function localAddress(path) {
  return process.platform === 'win32' ? '\\\\.\\pipe\\rutis-test-' + randomUUID() : path
}

export async function localChild(runner, args) {
  if (process.platform !== 'win32') {
    const child = spawn(process.execPath, [runner, 'fd:3', ...args], { stdio: ['ignore', 'ignore', 'pipe', 'pipe'] })
    return [child, child.stdio[3]]
  }
  const address = localAddress()
  const server = createServer()
  server.listen(address)
  await once(server, 'listening')
  const child = spawn(process.execPath, [runner, address, ...args], { stdio: ['ignore', 'ignore', 'pipe'] })
  try {
    const [socket] = await within('local channel', once(server, 'connection'))
    return [child, socket]
  } catch (error) {
    child.kill()
    throw error
  } finally {
    server.close()
  }
}
