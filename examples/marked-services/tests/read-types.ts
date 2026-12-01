import type { Context } from '@arcships/rutis'
import type { ServiceReads } from './service-reads.js'

declare const ctx: Context
declare const dynamicName: string
const services: ServiceReads = ctx
await services.use('calendar').get(1)
await services.get('calendar')?.get(1)
// @ts-expect-error the host exports calendar
services.use('calender')
// @ts-expect-error an optional service can be absent
await services.get('calendar').get(1)
ctx.use<{ ping(): void }>(dynamicName).ping()
