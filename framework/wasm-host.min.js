const enc=new TextEncoder(),dec=new TextDecoder();
export async function load(url){
const res=fetch(url);
let inst;
try{inst=(await WebAssembly.instantiateStreaming(res,{})).instance;}
catch(e){inst=(await WebAssembly.instantiate(await(await fetch(url)).arrayBuffer(),{})).instance;}
return host(inst.exports);
}
export function host(x){
return{
exports:x,
step(msg,now=Date.now()){
x.pure_reset();
const b=enc.encode(msg),p=Number(x.pure_in(BigInt(b.length)));
new Uint8Array(x.memory.buffer,p+8,b.length).set(b);
const o=Number(x.pure_step(BigInt(p),BigInt(now)));
const n=Number(new DataView(x.memory.buffer).getBigInt64(o,true));
return dec.decode(new Uint8Array(x.memory.buffer,o+8,n));
},
};
}
