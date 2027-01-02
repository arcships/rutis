import { appendFileSync } from 'node:fs'
import { definePlugin } from 'SDK'

export default definePlugin({
  inject: ['feedback'],
  provides: { foreign: { read: 'sync' } },
  apply(ctx, { n }) {
    if (n === 13) throw new Error('candidate refused')
    const owner = ctx.use('feedback')
    const record = phase => appendFileSync(new URL('lifecycle', import.meta.url),
      `${process.ppid} ${process.pid} ${phase} ${n}\n`)
    record('load')
    ctx.provide('foreign', { read() { return owner.echo(n) } })
    return () => record('close')
  }
})
