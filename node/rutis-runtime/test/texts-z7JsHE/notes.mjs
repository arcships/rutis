import { definePlugin } from 'file:///D:/code/rutis-cpp-review/node/rutis/src/index.mjs'
export default definePlugin({ apply(ctx) { ctx.provide('llm', { ask() { return 1 } }) } })
