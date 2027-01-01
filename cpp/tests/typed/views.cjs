let held
exports.echo=x=>x
exports.remember=x=>{
    if(!Buffer.isBuffer(x)) throw Error("not a Buffer")
    held=x
    x[0]=17
    return x.subarray(1,-1)
}
exports.relay=x=>{
    const {parse,stringify}=JSON
    JSON.parse=JSON.stringify=()=>{throw Error("JSON codec used during JS call")}
    try {return rutis.call("py","remember",x.subarray(2))}
    finally {Object.assign(JSON,{parse,stringify})}
}
exports.create=()=>{
    const x=Buffer.alloc(1024)
    x[10]=123
    const result=rutis.call("py","remember",x)
    result[2]=44
    if(x[0]!==17 || x[3]!==44) throw Error("Buffer copied")
    x.buffer.transfer()
    if(x.length!==0) throw Error("transfer failed")
    return result
}
exports.aliases=()=>{
    const b=Buffer.from("abcdef")
    return [b,new Uint8Array(b.buffer,b.byteOffset+2,3),b.buffer,b.byteOffset]
}
exports.resizable=()=>{
    const b=new ArrayBuffer(128,{maxByteLength:256})
    const bytes=new Uint8Array(b)
    bytes[10]=123
    const result=rutis.call("py","remember",bytes)
    if(bytes[0]!==0) throw Error("resizable buffer was aliased")
    b.resize(1)
    return result
}
exports.detached=()=>{
    const ab=new ArrayBuffer(100)
    ab.transfer()
    return ab
}
exports.fetch=async()=>held
exports.foreign=()=>Buffer.from("abc")
exports.cycle=()=>{const a={};a.self=a;return a}
exports.makePeer=x=>{
    const other={parent:x,n:42}
    x.peer=other
    return other
}
exports.makeRing=()=>{
    const x={}
    x.self=x
    if(rutis.call("py","makePeer",x)!==x.peer) throw Error("split ring")
    return rutis.view(x)
}
exports.graph=()=>{
    const root={list:[1],text:'猫'.repeat(512)}
    root.self=root
    return rutis.view(root)
}
exports.readGraph=x=>[x.list[1],x.text.length,x.text[0]]
exports.invalid=()=>new Uint32Array(2)
exports.overflow=()=>1n<<64n
exports.malformed=()=>new Map()
