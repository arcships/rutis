import { definePlugin } from 'file:///D:/code/rutis-cpp-review/node/rutis/src/index.mjs'
export default definePlugin({ inject: ['llm'], apply(ctx) { ctx.use('llm').other() } })
