// A DLL without an exported initializer can link and still fail to load.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const addon = require(process.argv[2])
const expected = JSON.parse(fs.readFileSync(process.argv[3], 'utf8'))
assert.equal(addon.abiVersion(), expected.abi_version)
assert.deepEqual(JSON.parse(addon.manifestJson()), expected)
console.log('PASS Node loaded the C++ binding and its complete operation catalog')
