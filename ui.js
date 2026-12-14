import{load}from"./wasm-host.js";
function split(out){
const b=new TextEncoder().encode(out),d=new TextDecoder(),fx=[];let p=0;
const num=()=>{let n=0;while(p<b.length&&b[p]!==58)n=n*10+b[p++]-48;p++;return n;};
const str=()=>{const n=num(),s=d.decode(b.subarray(p,p+n));p+=n;return s;};
const view=str();
while(p<b.length){const f=[];for(let k=num();k>0;k--)f.push(str());fx.push(f);}
return[view,fx];
}
const LOG=5000;
export async function start(root,url,flags="",now,hot=false){
let app=await load(url);
let busy=false;const queue=[],log=[];
const files=new Map(),xhrs=new Map();let nfile=0;
const RASTER=["image/png","image/jpeg","image/gif","image/webp","image/avif"],clean=s=>String(s).split("\t").join(" ").split("\n").join(" ").split("\r").join(" ");
const lines=list=>[...(list||[])].map(f=>{const id="f"+ ++nfile;files.set(id,f);
return[id,clean(f.name),f.size,clean(f.type),RASTER.includes(f.type)?URL.createObjectURL(f):""].join("\t");}).join("\n");
function send(kind,arg,value){
queue.push(kind+"\t"+arg+"\t"+value);drain();
}
function drain(){
if(busy)return;busy=true;
while(queue.length){
let out;const m=queue.shift(),t=now??Date.now();
try{out=app.step(m,t);now=undefined;}catch(e){console.error("pure: the step trapped; the state is unchanged",e);
if(hot)shout("The step trapped; the state is unchanged.","message: "+m.split("\t").join(" | ")+"\n\n"+(e&&e.stack||e));continue;}
if(hot&&log.length<=LOG)log.push([m,t]);
const[view,fx]=split(out);
morph(root,view);dialogs();watch();
for(const f of fx)effect(f);
}
busy=false;
}
let swaps=0;
async function swap(next){
if(log.length>LOG){location.reload();return;}
const x=await load(next);busy=true;let out;
try{for(const[m,t]of log)out=x.step(m,t);}
catch(e){console.error("pure: the new module trapped replaying this page's messages; keeping the old one",e);
shout("The new module trapped replaying this page's messages; the old one keeps running.",String(e&&e.stack||e));busy=false;drain();return;}
app=x;swaps++;shout();if(out){morph(root,split(out)[0]);dialogs();watch();}busy=false;
drain();
}
let box=null;
function shout(title,text){
if(!hot)return;if(box){box.remove();box=null;}if(!title)return;
box=document.createElement("div");box.id="pure-dev-error";box.setAttribute("role","alert");
box.style.cssText="position:fixed;inset:auto 0 0 0;max-height:60vh;overflow:auto;z-index:2147483647;background:#1d1f21;color:#f5f5f5;border-top:4px solid #e5484d;padding:12px 16px;font:13px/1.45 ui-monospace,Menlo,monospace";
const h=document.createElement("strong"),pre=document.createElement("pre"),x=document.createElement("button");
h.textContent=title;pre.textContent=text||"";pre.style.cssText="margin:8px 0 0;white-space:pre-wrap";x.textContent="Dismiss";x.style.cssText="float:right";x.onclick=()=>shout();
box.append(x,h,pre);document.body.appendChild(box);
}
if(hot){
let tag=null,n=0,looking=false,failing="";
setInterval(async()=>{
if(looking)return;looking=true;
try{const r=await fetch(url,{method:"HEAD",cache:"no-store"}),t=r.headers.get("etag")||r.headers.get("last-modified");
if(r.ok&&t){if(tag!==null&&t!==tag)await swap(url+(url.includes("?")?"&":"?")+"hot="+ ++n);tag=t;}
const e=await fetch(url.split("?")[0]+".err",{cache:"no-store"}),txt=e.ok?await e.text():"";
if(txt!==failing){failing=txt;if(txt)shout("The last save did not build; the page runs the module before it.",txt);else if(box&&box.dataset.build)shout();}
if(txt&&box)box.dataset.build="1";}
catch(e){}finally{looking=false;}
},300);
}
const socks=new Map();
function sock(tag,url){
const o={url,ws:null,wait:1000,timer:0,done:false};
const href=new URL(url,location.href);if(href.protocol==="http:"||href.protocol==="https:")href.protocol=href.protocol==="https:"?"wss:":"ws:";
const connect=()=>{
const ws=o.ws=new WebSocket(href.href);let opened=0;
ws.onopen=()=>{opened=Date.now();send(tag,"open","");};
ws.onmessage=e=>{if(typeof e.data==="string")send(tag,"message",e.data);};
ws.onclose=e=>{if(o.done||o.ws!==ws)return;if(opened&&Date.now()-opened>10000)o.wait=1000;send(tag,"closed",String(e.code));
o.timer=setTimeout(connect,o.wait);o.wait=Math.min(o.wait*2,30000);};
};
o.stop=()=>{o.done=true;clearTimeout(o.timer);if(o.ws)o.ws.close(1000);};
connect();return o;
}
function effect(f){
switch(f[0]){
case"fetch":{
const[,tag,method,url,body,type]=f,init={method,credentials:"same-origin",headers:{}};
if(method!=="GET"&&method!=="HEAD"){init.body=body;if(type)init.headers["content-type"]=type;}
fetch(url,init).then(async r=>send(tag,r.status,await r.text()),()=>send(tag,0,""));
break;
}
case"go":history.pushState(null,"",f[1]);scrollTo(0,0);send("url",0,location.pathname+location.search);break;
case"replace":history.replaceState(null,"",f[1]);break;
case"after":setTimeout(()=>send(f[2],0,""),+f[1]);break;
case"focus":{const el=root.querySelector(f[1]);if(el)el.focus();break;}
case"title":if(f[1])document.title=f[1];break;
case"store":try{if(f[2])localStorage.setItem(f[1],f[2]);else localStorage.removeItem(f[1]);}catch(e){}break;
case"recall":{let v="";try{v=localStorage.getItem(f[1])||"";}catch(e){}send(f[2],"",v);break;}
case"upload":{
const[,tag,prog,method,url,id,name]=f,file=files.get(id);
if(!file){send(tag,0,"");break;}
const x=new XMLHttpRequest();let pct=-1;xhrs.set(tag,x);x.open(method,url);
if(prog)x.upload.onprogress=e=>{const p=e.total?Math.floor(e.loaded*100/e.total):0;if(p!==pct){pct=p;send(prog,e.loaded,String(e.total));}};
x.onload=()=>{xhrs.delete(tag);send(tag,x.status,x.responseText);};
x.onerror=x.onabort=()=>{xhrs.delete(tag);send(tag,0,"");};
if(name){const d=new FormData();d.append(name,file,file.name);x.send(d);}
else{if(file.type)x.setRequestHeader("content-type",file.type);x.send(file);}
break;
}
case"abort":{const x=xhrs.get(f[1]);if(x)x.abort();break;}
case"socket":{const[,tag,url]=f,o=socks.get(tag);if(o&&o.url===url)break;if(o)o.stop();socks.set(tag,sock(tag,url));break;}
case"say":{const o=socks.get(f[1]);if(o&&o.ws&&o.ws.readyState===1)o.ws.send(f[2]);break;}
case"scroll":{const el=root.querySelector(f[1]);if(el)el.scrollTop=+f[2];break;}
case"hangup":{const o=socks.get(f[1]);if(o){o.stop();socks.delete(f[1]);}break;}
}
}
const openers=new Map();
function dialogs(){
for(const[d,o]of openers)if(!d.isConnected||!d.open){openers.delete(d);if(!d.isConnected&&o&&o.isConnected)o.focus();}
for(const d of root.querySelectorAll("dialog[data-modal]"))if(!d.open){openers.set(d,document.activeElement);try{d.showModal();}catch(e){}}
}
root.addEventListener("close",e=>{const d=e.target;if(d.tagName==="DIALOG"&&d.isConnected&&d.dataset.cancel)send(d.dataset.cancel,d.dataset.arg||"","");},true);
root.addEventListener("click",e=>{const d=e.target;if(d.tagName!=="DIALOG"||!d.open||!d.dataset.cancel)return;
const r=d.getBoundingClientRect();if(e.clientX<r.left||e.clientX>r.right||e.clientY<r.top||e.clientY>r.bottom)d.close();});
root.addEventListener("keydown",e=>{
if(e.isComposing||!e.key)return;
const k=(e.ctrlKey?"ctrl+":"")+(e.altKey?"alt+":"")+(e.metaKey?"meta+":"")+(e.shiftKey&&e.key.length>1?"shift+":"")+e.key;
for(let t=e.target;t&&t.nodeType===1;t=t===root?null:t.parentNode)
if(t.dataset.keydown&&(t.dataset.keys||"").split(" ").includes(k)){e.preventDefault();send(t.dataset.keydown,t.dataset.arg||"",k);return;}
});
const frame=new Set(),seen=new WeakSet();
const where=t=>{if(frame.has(t))return;frame.add(t);requestAnimationFrame(()=>{frame.delete(t);if(t.isConnected)send(t.dataset.scroll,t.dataset.arg||"",Math.round(t.scrollTop)+" "+t.clientHeight);});};
const sizes=typeof ResizeObserver!=="undefined"?new ResizeObserver(es=>{for(const e of es)if(e.target.dataset.scroll)where(e.target);}):null;
function watch(){if(sizes)for(const t of root.querySelectorAll("[data-scroll]"))if(!seen.has(t)){seen.add(t);sizes.observe(t);}}
root.addEventListener("scroll",e=>{const t=e.target;if(t.dataset&&t.dataset.scroll&&root.contains(t))where(t);},true);
const target=e=>{const t=e.target.closest&&e.target.closest("[data-ev]");return t&&root.contains(t)?t:null;};
root.addEventListener("click",e=>{
const t=target(e);if(!t||t.tagName==="FORM"||t.tagName==="INPUT"||t.tagName==="TEXTAREA"||t.tagName==="SELECT")return;
if(t.tagName==="BUTTON"&&t.type==="submit"&&t.form&&t.form.dataset.ev&&!t.dataset.ev)return;
if(t.tagName==="A"&&(e.ctrlKey||e.metaKey||e.shiftKey||e.altKey||e.button!==0||t.target==="_blank"||t.hasAttribute("download")))return;
e.preventDefault();send(t.dataset.ev,t.dataset.arg||"",t.getAttribute("href")||"");
});
root.addEventListener("submit",e=>{
const t=target(e);if(!t)return;e.preventDefault();
send(t.dataset.ev,t.dataset.arg||"",new URLSearchParams(new FormData(t)).toString());
});
const field=e=>{
const t=target(e);if(!t||!("value"in t)||t.tagName==="BUTTON"||t.tagName==="FORM")return;
if(t.type==="file"){if(e.type!=="input")send(t.dataset.ev,t.dataset.arg||"",lines(t.files));return;}
if(e.type==="input"&&(e.isComposing||t.type==="checkbox"||t.type==="radio"||t.tagName==="SELECT"))return;
send(t.dataset.ev,t.dataset.arg||"",t.type==="checkbox"?(t.checked?"1":""):t.value);
};
root.addEventListener("input",field);
root.addEventListener("change",e=>{const t=e.target;if(t.type==="checkbox"||t.type==="radio"||t.type==="file"||t.tagName==="SELECT")field(e);});
const zone=e=>{const t=e.target.closest&&e.target.closest("[data-drop]");return t&&root.contains(t)?t:null;};
root.addEventListener("dragover",e=>{if(zone(e)&&e.dataTransfer&&[...e.dataTransfer.types].includes("Files")){e.preventDefault();e.dataTransfer.dropEffect="copy";}});
root.addEventListener("drop",e=>{const t=zone(e);if(!t||!e.dataTransfer||!e.dataTransfer.files.length)return;e.preventDefault();send(t.dataset.drop,t.dataset.arg||"",lines(e.dataTransfer.files));});
root.addEventListener("compositionend",e=>field({type:"compositionend",target:e.target}));
let held=null;
const unhold=()=>{if(held&&held.moved){held.row.classList.remove("dragging");held.row.style.transform="";}held=null;};
root.addEventListener("pointerdown",e=>{
const h=e.target.closest&&e.target.closest("[data-drag]"),row=h&&h.closest("[data-key]");
if(!row||!root.contains(h)||e.button!==0)return;
held={h,row,kind:h.dataset.drag,y0:e.clientY,id:e.pointerId,moved:false,at:-1};
try{h.setPointerCapture(e.pointerId);}catch(x){}
});
root.addEventListener("pointermove",e=>{
if(!held||e.pointerId!==held.id)return;
const dy=e.clientY-held.y0;if(!held.moved&&Math.abs(dy)<5)return;
held.moved=true;held.row.classList.add("dragging");held.row.style.transform="translateY("+dy+"px)";
const others=[...held.row.parentElement.children].filter(n=>n!==held.row&&n.hasAttribute("data-key")&&!going.has(n));
held.at=others.filter(n=>{const b=n.getBoundingClientRect();return b.top+b.height/2<e.clientY;}).length;
e.preventDefault();
});
root.addEventListener("pointerup",e=>{
if(!held||e.pointerId!==held.id)return;
const d=held;unhold();
if(d.moved){const eat=x=>{x.stopPropagation();x.preventDefault();};addEventListener("click",eat,{capture:true,once:true});setTimeout(()=>removeEventListener("click",eat,{capture:true}),0);send(d.kind,d.row.getAttribute("data-key"),String(d.at));}
});
root.addEventListener("pointercancel",unhold);
root.addEventListener("focusout",e=>{const t=e.target;if(t.dataset&&t.dataset.blur&&root.contains(t))send(t.dataset.blur,t.dataset.arg||"",t.value);});
addEventListener("popstate",()=>send("url",0,location.pathname+location.search));
addEventListener("online",()=>send("net","1",""));addEventListener("offline",()=>send("net","0",""));
const typed=[...root.querySelectorAll("input,textarea,select")].filter(t=>t.dataset.ev&&
(t.type==="file"?t.files&&t.files.length>0:t.type==="checkbox"||t.type==="radio"?t.checked!==t.defaultChecked:t.tagName==="SELECT"?[...t.options].some(o=>o.selected!==o.defaultSelected):t.value!==t.defaultValue))
.map(t=>[t,t.type==="checkbox"||t.type==="radio"?t.checked:t.type==="file"?null:t.value]);
send("init","",flags);watch();send("net",navigator.onLine===false?"0":"1","");
let tzName="";try{tzName=Intl.DateTimeFormat().resolvedOptions().timeZone||"";}catch(e){}
send("env",tzName,(navigator.languages&&navigator.languages.length?navigator.languages:[navigator.language||""]).join(","));
for(const[t,v]of typed)if(root.contains(t)){
if(typeof v==="boolean")t.checked=v;else if(v!==null)t.value=v;
field({type:"change",target:t});
}
return{send,swap,get swaps(){return swaps;}};
}
const mount=typeof document!=="undefined"&&document.getElementById("pure-root");
export const ready=mount&&mount.dataset.wasm
?start(mount,mount.dataset.wasm,mount.dataset.flags||"",mount.dataset.now?+mount.dataset.now:undefined,"hot"in mount.dataset)
.then(app=>(window.pure=app),e=>console.error("pure: the module did not start; the page stays as served",e))
:null;
const swMeta=typeof document!=="undefined"&&document.querySelector('meta[name="pure-sw"]');
if(swMeta&&mount&&!("hot"in mount.dataset)&&typeof navigator!=="undefined"&&"serviceWorker"in navigator)
navigator.serviceWorker.register(swMeta.content).then(()=>navigator.serviceWorker.ready)
.then(r=>r.active&&r.active.postMessage({keep:[location.pathname+location.search,new URL(mount.dataset.wasm,location.href).href,import.meta.url,new URL("wasm-host.js",import.meta.url).href]}))
.catch(e=>console.warn("pure: no service worker, so no offline copy",e));
const composing=new WeakSet();
addEventListener("compositionstart",e=>composing.add(e.target),true);
addEventListener("compositionend",e=>composing.delete(e.target),true);
export function morph(root,html){
const t=document.createElement("template");t.innerHTML=html;kids(root,t.content);
}
const key=n=>n.nodeType===1?n.getAttribute("data-key"):null;
const same=(a,b)=>a.nodeType===b.nodeType&&a.nodeName===b.nodeName&&key(a)===key(b);
function kids(a,b){
const keyed=new Map();for(let x=a.firstChild;x;x=x.nextSibling){const k=key(x);if(k!==null&&!going.has(x))keyed.set(k,x);}
const live=n=>{while(n&&going.has(n))n=n.nextSibling;return n;};
let x=live(a.firstChild);
for(let y=b.firstChild;y;){
const ny=y.nextSibling,k=key(y);
if(k!==null&&keyed.has(k)&&keyed.get(k)!==x&&same(keyed.get(k),y)){const m=keyed.get(k);a.insertBefore(m,x);x=m;}
if(!x){a.appendChild(y);enter(y);}
else if(!same(x,y)){a.insertBefore(y,x);enter(y);}
else{patch(x,y);x=live(x.nextSibling);}
y=ny;
}
while(x){const n=live(x.nextSibling);drop(a,x);x=n;}
}
const still=()=>typeof matchMedia==="function"&&matchMedia("(prefers-reduced-motion: reduce)").matches;
const going=new WeakSet();
function enter(y){
if(y.nodeType!==1||still())return;
for(const n of[y,...y.querySelectorAll("[data-enter]")]){
const c=n.getAttribute("data-enter");if(!c)continue;
n.classList.add(c);requestAnimationFrame(()=>requestAnimationFrame(()=>n.classList.remove(c)));
}
}
const ms=t=>Math.max(0,...t.split(",").map(v=>(parseFloat(v)||0)*(v.trim().endsWith("ms")?1:1000)));
function drop(a,x){
const c=x.nodeType===1?x.getAttribute("data-leave"):null;
if(!c||still()){a.removeChild(x);return;}
going.add(x);x.inert=true;x.setAttribute("aria-hidden","true");x.classList.add(c);
const s=getComputedStyle(x),wait=Math.max(ms(s.transitionDuration)+ms(s.transitionDelay),ms(s.animationDuration)+ms(s.animationDelay));
const done=()=>{if(x.parentNode)x.parentNode.removeChild(x);};
if(wait>0)setTimeout(done,wait+20);else done();
}
function patch(x,y){
if(x.nodeType===3||x.nodeType===8){if(x.data!==y.data)x.data=y.data;return;}
for(const{name,value}of y.attributes)if(x.getAttribute(name)!==value)x.setAttribute(name,value);
for(const{name}of[...x.attributes])if(!y.hasAttribute(name)&&!(name==="open"&&x.tagName==="DIALOG"))x.removeAttribute(name);
if(x.tagName==="SELECT")kids(x,y);
if((x.tagName==="INPUT"&&x.type!=="file")||x.tagName==="TEXTAREA"||x.tagName==="SELECT"){
if(!composing.has(x)&&"value"in x){const v=x.tagName==="TEXTAREA"?y.textContent:x.tagName==="SELECT"?((y.querySelector("option[selected]")||y.querySelector("option")||{}).value??""):y.getAttribute("value")||"";if(x.value!==v)x.value=v;}
if(x.type==="checkbox"||x.type==="radio")x.checked=y.hasAttribute("checked");
}
if("disabled"in x)x.disabled=y.hasAttribute("disabled");
if(x.tagName!=="TEXTAREA"&&x.tagName!=="SELECT")kids(x,y);
}
