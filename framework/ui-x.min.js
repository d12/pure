export function attach({root,send,going,hot,url,swap}){
const files=new Map(),xhrs=new Map();let nfile=0;
const RASTER=["image/png","image/jpeg","image/gif","image/webp","image/avif"],clean=s=>String(s).split("\t").join(" ").split("\n").join(" ").split("\r").join(" ");
const lines=list=>[...(list||[])].map(f=>{const id="f"+ ++nfile;files.set(id,f);
return[id,clean(f.name),f.size,clean(f.type),RASTER.includes(f.type)?URL.createObjectURL(f):""].join("\t");}).join("\n");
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
const save=(name,blob)=>{const a=document.createElement("a"),u=URL.createObjectURL(blob);a.href=u;a.download=name;document.body.appendChild(a);a.click();a.remove();setTimeout(()=>URL.revokeObjectURL(u),1000);};
function effect(f){
switch(f[0]){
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
case"download":save(f[1],new Blob([f[3]],{type:f[2]}));break;
case"png":{
const[,name,svg,scale,bg]=f,img=new Image(),u=URL.createObjectURL(new Blob([svg],{type:"image/svg+xml"}));
img.onload=()=>{const c=document.createElement("canvas"),k=(+scale||100)/100;c.width=Math.max(1,Math.round(img.width*k));c.height=Math.max(1,Math.round(img.height*k));
const g=c.getContext("2d");if(bg){g.fillStyle=bg;g.fillRect(0,0,c.width,c.height);}g.drawImage(img,0,0,c.width,c.height);URL.revokeObjectURL(u);
c.toBlob(b=>b&&save(name,b),"image/png");};
img.onerror=()=>URL.revokeObjectURL(u);img.src=u;break;
}
case"copy":try{navigator.clipboard.writeText(f[1]).catch(()=>{});}catch(e){}break;
case"read":{const file=files.get(f[2]);if(!file){send(f[1],0,"");break;}file.text().then(t=>send(f[1],200,t),()=>send(f[1],0,""));break;}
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
addEventListener("keydown",e=>{
const f=e.target;
if(e.isComposing||!e.key||e.defaultPrevented||(f&&(f.isContentEditable||["INPUT","TEXTAREA","SELECT"].includes(f.tagName))))return;
const k=(e.ctrlKey||e.metaKey?"ctrl+":"")+(e.altKey?"alt+":"")+(e.shiftKey&&e.key.length>1?"shift+":"")+e.key;
for(const t of root.querySelectorAll("[data-keydown][data-global]"))if((t.dataset.keys||"").split(" ").includes(k)){e.preventDefault();send(t.dataset.keydown,t.dataset.arg||"",k);return;}
});
root.addEventListener("keydown",e=>{
if(e.isComposing||!e.key)return;
const k=(e.ctrlKey?"ctrl+":"")+(e.altKey?"alt+":"")+(e.metaKey?"meta+":"")+(e.shiftKey&&e.key.length>1?"shift+":"")+e.key;
for(let t=e.target;t&&t.nodeType===1;t=t===root?null:t.parentNode)
if(t.dataset.keydown&&(t.dataset.keys||"").split(" ").includes(k)){e.preventDefault();send(t.dataset.keydown,t.dataset.arg||"",k);return;}
});
const frame=new Set(),seen=new WeakSet();
const where=t=>{if(frame.has(t))return;frame.add(t);requestAnimationFrame(()=>{frame.delete(t);if(t.isConnected)send(t.dataset.scroll,t.dataset.arg||"",Math.round(t.scrollTop)+" "+t.clientHeight);});};
const sizes=typeof ResizeObserver!=="undefined"?new ResizeObserver(es=>{for(const e of es){const t=e.target;if(t.dataset.scroll)where(t);
if(t.dataset.pointer&&t.isConnected)send(t.dataset.pointer,"size",Math.round(t.clientWidth||t.getBoundingClientRect().width)+" "+Math.round(t.clientHeight||t.getBoundingClientRect().height));}}):null;
function watch(){if(sizes)for(const t of root.querySelectorAll("[data-scroll],[data-pointer]"))if(!seen.has(t)){seen.add(t);sizes.observe(t);}}
root.addEventListener("scroll",e=>{const t=e.target;if(t.dataset&&t.dataset.scroll&&root.contains(t))where(t);},true);
const zone=e=>{const t=e.target.closest&&e.target.closest("[data-drop]");return t&&root.contains(t)?t:null;};
root.addEventListener("dragover",e=>{if(zone(e)&&e.dataTransfer&&[...e.dataTransfer.types].includes("Files")){e.preventDefault();e.dataTransfer.dropEffect="copy";}});
root.addEventListener("drop",e=>{const t=zone(e);if(!t||!e.dataTransfer||!e.dataTransfer.files.length)return;e.preventDefault();send(t.dataset.drop,t.dataset.arg||"",lines(e.dataTransfer.files));});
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
const pmods=e=>(e.shiftKey?1:0)|(e.altKey?2:0)|(e.ctrlKey||e.metaKey?4:0);
const pxy=(t,e)=>{const r=t.getBoundingClientRect();return Math.round(e.clientX-r.left)+" "+Math.round(e.clientY-r.top);};
const surface=e=>{for(let t=e.target;t&&t.nodeType===1;t=t===root?null:t.parentNode)if(t.dataset&&t.dataset.pointer)return t;return null;};
let pmove=null,pwheel=null,pframe=0,pheld=null;
const pflush=()=>{cancelAnimationFrame(pframe);pframe=0;
if(pmove){const m=pmove;pmove=null;if(m.t.isConnected)send(m.t.dataset.pointer,"move",m.v);}
if(pwheel){const w=pwheel;pwheel=null;if(w.t.isConnected)send(w.t.dataset.pointer,"wheel",w.xy+" "+Math.round(w.dx)+" "+Math.round(w.dy)+" "+w.m);}};
const plater=()=>{if(!pframe)pframe=requestAnimationFrame(pflush);};
root.addEventListener("pointerdown",e=>{const t=surface(e);if(!t)return;pflush();pheld=t;
try{t.setPointerCapture(e.pointerId);}catch(x){}
send(t.dataset.pointer,"down",pxy(t,e)+" "+e.button+" "+pmods(e));});
root.addEventListener("pointermove",e=>{const t=pheld||surface(e);if(!t)return;pmove={t,v:pxy(t,e)+" "+e.buttons+" "+pmods(e)};plater();});
root.addEventListener("pointerup",e=>{const t=pheld||surface(e);pheld=null;if(!t)return;pflush();send(t.dataset.pointer,"up",pxy(t,e)+" "+e.button+" "+pmods(e));});
root.addEventListener("pointercancel",e=>{const t=pheld;pheld=null;if(t){pflush();send(t.dataset.pointer,"up",pxy(t,e)+" 0 0");}});
root.addEventListener("pointerout",e=>{const t=surface(e);if(t&&!pheld&&!t.contains(e.relatedTarget)){pflush();send(t.dataset.pointer,"leave","");}});
root.addEventListener("dblclick",e=>{const t=surface(e);if(!t)return;pflush();send(t.dataset.pointer,"dbl",pxy(t,e)+" 0 "+pmods(e));});
root.addEventListener("wheel",e=>{const t=surface(e);if(!t)return;e.preventDefault();
const k=e.deltaMode===1?16:e.deltaMode===2?400:1;
if(!pwheel||pwheel.t!==t)pwheel={t,dx:0,dy:0};pwheel.xy=pxy(t,e);pwheel.m=pmods(e);pwheel.dx+=e.deltaX*k;pwheel.dy+=e.deltaY*k;plater();},{passive:false});
const still=()=>typeof matchMedia==="function"&&matchMedia("(prefers-reduced-motion: reduce)").matches;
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
const swMeta=document.querySelector('meta[name="pure-sw"]');
if(swMeta&&!hot&&"serviceWorker"in navigator)
navigator.serviceWorker.register(swMeta.content).then(()=>navigator.serviceWorker.ready)
.then(r=>r.active&&r.active.postMessage({keep:[location.pathname+location.search,new URL(url,location.href).href,...["ui.js","ui-x.js"].map(f=>new URL(f,import.meta.url).href)]}))
.catch(e=>console.warn("pure: no service worker, so no offline copy",e));
return{effect,after(){dialogs();watch();},lines,shout,enter,drop};
}
