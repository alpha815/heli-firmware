/**
 * App_PortalPage.h
 * Device page HTML served by App_Portal: self-contained, no external requests.
 **/
#pragma once

static const char kPortalPage[] = R"HTML(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Helia display</title>
<style>
:root{color-scheme:dark;--bg:#111417;--card:#1b2025;--line:#2c333a;--fg:#e8ecef;--dim:#98a2ab;--acc:#4fb3d9;--good:#5cc98b;--bad:#ef7a6b}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.45 system-ui,sans-serif}
main{max-width:30rem;margin:0 auto;padding:1.25rem 1rem 3rem}
h1{font-size:1.4rem;margin:.25rem 0 0}h2{font-size:1.05rem;margin:0 0 .75rem}
.sub{color:var(--dim);font-size:.9rem;margin:0 0 1.25rem}
section{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:1rem;margin:0 0 1rem}
label{display:block;font-size:.85rem;color:var(--dim);margin:.6rem 0 .2rem}
input{width:100%;padding:.6rem .7rem;border-radius:8px;border:1px solid var(--line);background:var(--bg);color:var(--fg);font:inherit}
input:focus{outline:2px solid var(--acc);border-color:transparent}
button{margin-top:.9rem;width:100%;padding:.7rem;border:0;border-radius:8px;background:var(--acc);color:#06222e;font:600 1rem system-ui,sans-serif}
button:disabled{opacity:.45}
.msg{min-height:1.3em;margin:.6rem 0 0;font-size:.9rem}.ok{color:var(--good)}.err{color:var(--bad)}
.kv{display:grid;grid-template-columns:auto 1fr;gap:.2rem .8rem;font-size:.9rem}.kv dt{color:var(--dim)}.kv dd{margin:0;word-break:break-all}
progress{width:100%;height:.6rem;margin-top:.8rem;accent-color:var(--acc)}
.foot{color:var(--dim);font-size:.8rem;text-align:center}
[hidden]{display:none!important}
</style></head><body><main>
<h1>Helia display</h1><p class="sub" id="ver">&nbsp;</p>

<section id="pair" hidden><h2>Pairing code</h2>
<label for="code">The code shown on the display</label>
<input id="code" inputmode="numeric" autocomplete="one-time-code" placeholder="123 456">
<button id="pairBtn">Continue</button><p class="msg" id="pairMsg"></p></section>

<section id="closed" hidden><h2>This page is closed</h2>
<p class="sub" id="closedWhy">Open it again on the display: Settings, Database, Keys.</p></section>

<div id="main" hidden>
<section><h2>Database</h2>
<dl class="kv"><dt>Status</dt><dd id="dbState">-</dd></dl>
<label for="url">Server address</label><input id="url" placeholder="http://influxdb.local:8086" autocapitalize="off" spellcheck="false">
<label for="org">Organization</label><input id="org" autocapitalize="off" spellcheck="false">
<label for="bucket">Bucket</label><input id="bucket" autocapitalize="off" spellcheck="false">
<label for="token">Token</label><input id="token" type="password" autocomplete="off" placeholder="">
<button id="dbBtn">Save</button><p class="msg" id="dbMsg"></p></section>

<section><h2>Firmware</h2>
<dl class="kv"><dt>Running</dt><dd id="fwCur">-</dd><dt>Built</dt><dd id="fwBuilt">-</dd></dl>
<label for="file">Firmware file (.bin)</label><input id="file" type="file" accept=".bin,application/octet-stream">
<p class="msg" id="fileInfo"></p>
<button id="fwBtn" disabled>Install</button><progress id="bar" max="100" value="0" hidden></progress>
<p class="msg" id="fwMsg"></p></section>
</div>
<p class="foot" id="left"></p>
<p class="foot">Sent over plain http on your local network. The page never shows a saved token.</p>
</main><script>
const $=id=>document.getElementById(id);
let code=(new URLSearchParams(location.search).get('c')||'').replace(/\D/g,'');
let info=null,leftS=0,timer=0,busy=false;
function msg(el,t,cls){el.textContent=t||'';el.className='msg'+(cls?' '+cls:'')}
function show(v){$('pair').hidden=v!=='pair';$('closed').hidden=v!=='closed';$('main').hidden=v!=='main'}
function closed(why){show('closed');if(why)$('closedWhy').textContent=why;clearInterval(timer);$('left').textContent=''}
async function api(path,opt){opt=opt||{};opt.headers=Object.assign({'X-Code':code},opt.headers||{});
 const r=await fetch(path,opt);let j={};try{j=await r.json()}catch(e){}
 if(r.status===401){show('pair');msg($('pairMsg'),j.error||'Wrong code','err');throw new Error('')}
 if(r.status===403){closed(j.error);throw new Error('')}
 if(!r.ok)throw new Error(j.error||('Error '+r.status));return j}
function tick(){if(busy)return;leftS=Math.max(0,leftS-1);
 $('left').textContent=leftS?'This page closes in '+Math.floor(leftS/60)+':'+String(leftS%60).padStart(2,'0'):'';
 if(!leftS)closed()}
async function load(){
 info=await api('/api/info');show('main');
 $('ver').textContent=info.version;$('fwCur').textContent=info.version;$('fwBuilt').textContent=info.built;
 for(const k of['url','org','bucket'])if(document.activeElement!==$(k))$(k).value=info[k];
 $('token').placeholder=info.token?'Saved - leave empty to keep it':'Not set';
 $('dbState').textContent=info.connected?'Connected':(info.error||'Not connected');
 $('dbState').className=info.connected?'ok':'err';
 leftS=info.left;clearInterval(timer);timer=setInterval(tick,1000);tick()}
$('pairBtn').onclick=()=>{code=$('code').value.replace(/\D/g,'');msg($('pairMsg'),'');load().catch(e=>e.message&&msg($('pairMsg'),e.message,'err'))};
$('dbBtn').onclick=async()=>{
 const f=new URLSearchParams();for(const k of['url','org','bucket'])f.set(k,$(k).value.trim());
 const t=$('token').value.trim();if(t)f.set('token',t);
 $('dbBtn').disabled=true;msg($('dbMsg'),'Saving...');
 try{const j=await api('/api/db',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:f.toString()});
  $('token').value='';
  if(j.closed){closed('Saved, token included. The display connects now; the page is closed.');return}
  msg($('dbMsg'),'Saved. The display connects now.','ok');setTimeout(()=>load().catch(()=>{}),4000)}
 catch(e){if(e.message)msg($('dbMsg'),e.message,'err')}
 $('dbBtn').disabled=false};
let image=null;
$('file').onchange=async()=>{image=null;$('fwBtn').disabled=true;msg($('fwMsg'),'');
 const f=$('file').files[0];if(!f)return msg($('fileInfo'),'');
 const h=new Uint8Array(await f.slice(0,288).arrayBuffer());
 const str=(o,n)=>new TextDecoder().decode(h.slice(o,o+n)).replace(/\0.*$/s,'');
 if(h.length<288||h[0]!==0xE9)return msg($('fileInfo'),'Not a firmware file.','err');
 if(info&&f.size>info.max)return msg($('fileInfo'),'Too big for this display.','err');
 msg($('fileInfo'),str(80,32)+' '+str(48,32)+', '+(f.size/1048576).toFixed(2)+' MB');
 image=f;$('fwBtn').disabled=false};
$('fwBtn').onclick=async()=>{if(!image)return;busy=true;$('fwBtn').disabled=$('file').disabled=true;
 const bar=$('bar'),PIECE=16384,size=image.size;bar.hidden=false;bar.value=0;msg($('fwMsg'),'Uploading...');
 try{let j={};
  for(let off=0;off<size;off+=PIECE){const end=Math.min(off+PIECE,size);
   if(end===size)msg($('fwMsg'),'Installing, about half a minute...');
   const r=await fetch('/api/ota',{method:'POST',body:image.slice(off,end),headers:{'X-Code':code,'X-Offset':String(off),'X-Total':String(size),'Content-Type':'application/octet-stream'}});
   try{j=await r.json()}catch(e){j={}}
   if(r.status===403){closed(j.error);return}
   if(!r.ok)throw new Error(j.error||('Error '+r.status));
   bar.value=Math.round(end*100/size)}
  msg($('fwMsg'),'Installed '+j.version+'.','ok');closed('Installed '+j.version+'. The display restarts with it now.')}
 catch(e){busy=false;$('fwBtn').disabled=$('file').disabled=false;bar.hidden=true;
  msg($('fwMsg'),e.message==='Failed to fetch'||e.name==='TypeError'?'Upload stopped: connection lost.':e.message,'err')}};
if(code)load().catch(e=>{if(e.message){show('main');msg($('dbMsg'),e.message,'err')}});else show('pair');
</script></body></html>
)HTML";
