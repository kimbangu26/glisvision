// Écrans distants : serveur HTTP minimal (une connexion = un fil), page web intégrée, images JPEG (WIC).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "remote.h"

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace zu {

namespace {

const char* const kPage = R"HTML(<!DOCTYPE html>
<html lang="fr"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#06070a">
<title>Zu · écran distant</title>
<style>
:root{--bg:#06070a;--card:#111318;--line:#262a33;--text:#eef0f4;--dim:#8a909c;--red:#ef4444;--redd:#3a0f12;--green:#22c55e;--greend:#0f2a19;--blue:#3b82f6;--amber:#f59e0b}
*{box-sizing:border-box}html,body{margin:0;background:var(--bg);color:var(--text);font:15px/1.35 "Segoe UI",Inter,system-ui,sans-serif}
button{font:inherit;color:inherit;cursor:pointer}
.mono{font-family:Consolas,"JetBrains Mono",monospace}
header{display:flex;align-items:center;gap:14px;padding:10px 16px;flex-wrap:wrap}
.logo{font-weight:800;font-size:22px;letter-spacing:.5px}
.who{color:var(--dim)}.who b{color:var(--text)}
.tabs{display:flex;gap:4px;flex-wrap:wrap}
.tab{background:none;border:1.5px solid transparent;border-radius:8px;padding:6px 12px;font-weight:700;color:#c9ced8}
.tab.on{border-color:var(--red);background:var(--redd);color:#fff}
.grow{flex:1}
.pill{border-radius:7px;padding:5px 10px;font-weight:700;font-size:14px}
.live{background:var(--red);color:#fff}.off{background:#1a1d24;color:var(--dim)}
.stat{color:var(--dim);font-size:14px}
.card{background:var(--card);border:1.5px solid var(--line);border-radius:12px;padding:14px}
.label{font-size:12px;letter-spacing:1.6px;font-weight:700;color:var(--dim);text-transform:uppercase;margin-bottom:8px}
.vid{position:relative;background:#000;border-radius:10px;overflow:hidden;aspect-ratio:16/9;border:2px solid var(--line)}
.vid img{width:100%;height:100%;object-fit:contain;display:block}
.vid .tag{position:absolute;left:0;top:0;padding:3px 9px;font:700 13px Consolas,monospace;border-bottom-right-radius:6px}
.vid .nm{position:absolute;left:0;right:0;bottom:0;padding:16px 12px 8px;font-weight:700;background:linear-gradient(transparent,rgba(0,0,0,.75))}
.pgm{border-color:var(--red)}.pgm .tag{background:var(--red)}
.pvw{border-color:var(--green)}.pvw .tag{background:var(--green);color:#03140a}
#mon{display:grid;grid-template-columns:1fr 360px;gap:16px;padding:0 16px 16px}
#mon aside{display:flex;flex-direction:column;gap:14px}
.meter{display:flex;gap:16px;align-items:stretch}
.bars{display:flex;gap:6px;height:190px}
.bar{width:16px;background:#0b0c10;border-radius:3px;position:relative;overflow:hidden}
.bar i{position:absolute;left:0;right:0;bottom:0;background:linear-gradient(to top,#22c55e 0,#22c55e 70%,#f59e0b 85%,#ef4444 100%);background-size:100% 190px;background-position:bottom}
.big{font:700 40px Consolas,monospace}
.multi{display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:10px}
.msg{border-color:var(--blue);background:#0d1424}
.msg .label{color:#93b4f8}.msg p{margin:0;font-weight:700;font-size:18px}
.kv{display:flex;justify-content:space-between;padding:3px 0}.kv span:first-child{color:var(--dim)}
#tel{display:grid;gap:14px;padding:0 16px 16px}
.top3{display:grid;grid-template-columns:1fr 1fr 420px;gap:14px}
.vlabel{font-size:12px;letter-spacing:1.6px;font-weight:700;margin:0 0 6px}
.trans{display:grid;grid-template-columns:1fr 1fr;gap:12px;height:100%}
.trans button{border:none;border-radius:12px;font-size:22px;font-weight:800}
.cut{background:#eceef2;color:#0b0c10}.auto{background:#2f6bff;color:#fff}.auto small{display:block;font-size:14px;font-weight:600;opacity:.9}
.btns{display:flex;flex-wrap:wrap;gap:10px}
.b{background:#181b22;border:1.5px solid var(--line);border-radius:10px;padding:12px 16px;min-width:150px;text-align:center}
.b b{display:block;font-size:18px}.b small{color:var(--dim)}
.b.pg{border-color:var(--red);background:#2a0f12}.b.pg small{color:#ff8a8a}
.b.pv{border-color:var(--green);background:var(--greend)}.b.pv small{color:var(--green)}
.b.white{background:#eceef2;color:#0b0c10}.b.white small{color:#333}
.b:disabled{opacity:.45;cursor:not-allowed}.trans button:disabled{opacity:.35;cursor:not-allowed}
.row4{display:grid;grid-template-columns:repeat(4,1fr);gap:14px}
.b.wide{width:100%}
.talk{border-color:var(--green);background:var(--greend)}
#login{max-width:420px;margin:12vh auto;padding:24px}
#login input{width:100%;font:700 34px Consolas,monospace;letter-spacing:8px;text-align:center;background:#0b0c10;color:#fff;border:1.5px solid var(--line);border-radius:10px;padding:12px;margin:14px 0}
#login button{width:100%;background:#2f6bff;border:none;border-radius:10px;padding:14px;font-weight:800;font-size:18px}
#toast{position:fixed;left:50%;bottom:20px;transform:translateX(-50%);background:#2a1d05;border:1.5px solid var(--amber);color:#ffd28a;padding:10px 18px;border-radius:10px;display:none;font-weight:600}
.hide{display:none!important}
@media (max-width:1100px){#mon{grid-template-columns:1fr}.top3{grid-template-columns:1fr 1fr}.row4{grid-template-columns:1fr 1fr}.trans{grid-column:span 2;height:120px}}
@media (max-width:640px){.top3,.row4{grid-template-columns:1fr}.trans{grid-column:auto}.b{min-width:120px}}
</style></head><body>
<div id="login" class="card hide">
 <div class="logo">ZU</div>
 <p>Écran distant de la régie. Entrez le code affiché sur la régie (Réglages → Réseau).</p>
 <input id="code" inputmode="numeric" maxlength="6" autocomplete="off" placeholder="······">
 <button onclick="login()">Se connecter</button>
 <p id="lerr" class="stat"></p>
</div>
<div id="app" class="hide">
<header>
 <span class="logo">ZU</span><span class="who" id="who"></span>
 <div class="tabs" id="tabs"></div>
 <span class="grow"></span>
 <span class="pill off" id="rec">REC —</span>
 <span class="pill off" id="live">HORS DIRECT</span>
 <span class="stat mono" id="net"></span>
 <button class="tab" id="sw" onclick="toggleMode()"></button>
</header>
<main id="mon" class="hide">
 <section>
  <div id="single" class="vid pgm"><img id="mainimg" alt=""><span class="tag" id="maintag">PGM</span><span class="nm" id="mainnm"></span></div>
  <div id="multi" class="multi hide"></div>
 </section>
 <aside>
  <div class="card"><div class="meter"><div class="bars"><div class="bar"><i id="ml"></i></div><div class="bar"><i id="mr"></i></div></div>
   <div><div class="label">Audio program</div><div class="big" id="lufs">—</div><div class="stat">LUFS intégré</div><p class="mono" id="peak">crête —</p><p class="mono stat" id="mom"></p></div></div></div>
  <div class="card"><div class="label" style="color:var(--green)">Prochain plan (PVW)</div><div class="vid pvw"><img id="pvwimg" alt=""><span class="tag">PVW</span><span class="nm" id="pvwnm"></span></div></div>
  <div class="card"><div class="label">Production</div><div id="prod"></div></div>
  <div class="card msg" id="msgcard"><div class="label">Message de la régie</div><p id="msg"></p></div>
 </aside>
</main>
<main id="tel" class="hide">
 <div class="top3">
  <div><div class="vlabel" style="color:var(--green)">PREVIEW</div><div class="vid pvw"><img id="tpvw" alt=""><span class="tag">PVW</span><span class="nm" id="tpvwnm"></span></div></div>
  <div><div class="vlabel" style="color:var(--red)">PROGRAM</div><div class="vid pgm"><img id="tpgm" alt=""><span class="tag">PGM</span><span class="nm" id="tpgmnm"></span></div></div>
  <div class="card"><div class="label">Transition</div><div class="trans"><button class="cut" onclick="cmd('cut')">CUT</button><button class="auto" onclick="cmd('auto')">AUTO<small id="transnm"></small></button></div></div>
 </div>
 <div class="card"><div class="label" id="srclabel">Sources → preview</div><div class="btns" id="srcs"></div></div>
 <div class="row4">
  <div class="card"><div class="label">Titres</div><div class="btns" id="titles"></div></div>
  <div class="card"><div class="label">Médias</div><div class="btns" id="medias"></div></div>
  <div class="card"><div class="label">Audio</div><div class="btns" id="audio"></div></div>
  <div class="card"><div class="label">Production</div><div class="btns" id="prodbtns"></div></div>
 </div>
 <div class="card msg" id="tmsgcard"><div class="label">Message de la régie</div><p id="tmsg"></p></div>
</main>
</div>
<div id="toast"></div>
<script>
const ROLES=["Réalisateur","Assistant","Cadreur","Observateur"];
const PERM={voir:0,commuter:1,titres:2,medias:3,audio:4,rec:5,direct:6};
let K=localStorage.getItem("zuk")||"",S=null,mode=null,view="pgm",rtt=0,lastOk=0;
const $=id=>document.getElementById(id);
// ne reconstruit un bloc que s'il a changé (sinon un appui pourrait tomber entre deux reconstructions)
function H(id){const e=$(id);return{set innerHTML(v){if(e._h!==v){e._h=v;e.innerHTML=v}}}}
function esc(s){return String(s).replace(/[&<>"]/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;"}[c]))}
function hms(s){if(s<0)return"—";s=Math.floor(s);const h=Math.floor(s/3600),m=Math.floor(s/60)%60,x=s%60;return String(h).padStart(2,"0")+":"+String(m).padStart(2,"0")+":"+String(x).padStart(2,"0")}
function toast(t){const e=$("toast");e.textContent=t;e.style.display="block";clearTimeout(toast.t);toast.t=setTimeout(()=>e.style.display="none",2500)}
function can(p){return S&&S.perms&&S.perms[S.role]&&S.perms[S.role][PERM[p]]>0}
async function login(){K=$("code").value.trim();const r=await fetch("/etat?k="+encodeURIComponent(K)).catch(()=>null);
 if(r&&r.ok){localStorage.setItem("zuk",K);start()}else{$("lerr").textContent=r&&r.status==429?"Trop d'essais : patientez une minute.":"Code refusé."}}
$("code").addEventListener("keydown",e=>{if(e.key==="Enter")login()});
async function poll(){const t0=performance.now();
 try{const r=await fetch("/etat?k="+encodeURIComponent(K),{cache:"no-store"});
  if(r.status===403){localStorage.removeItem("zuk");location.reload();return}
  S=await r.json();rtt=Math.round(performance.now()-t0);lastOk=Date.now();render()}catch(e){}
 const age=Date.now()-lastOk;$("net").textContent=age>3000?"régie injoignable…":(S?S.fw+"×"+S.fh+" · "+rtt+" ms":"");$("net").style.color=age>3000?"var(--amber)":"";
 setTimeout(poll,400)}
function feed(img,name,ms){const go=()=>{if(!img.isConnected)return;const f=typeof name==="function"?name():name;
 if(!f){setTimeout(go,500);return}img.onload=()=>setTimeout(go,ms);img.onerror=()=>setTimeout(go,1000);img.src="/img/"+f+".jpg?k="+encodeURIComponent(K)+"&t="+Date.now()};go()}
async function cmd(a,s){const r=await fetch("/cmd?k="+encodeURIComponent(K)+"&a="+a+"&s="+encodeURIComponent(s||"")).catch(()=>null);
 if(!r)toast("Régie injoignable");else if(r.status===403)toast("Non autorisé pour le rôle "+(S?ROLES[S.role]:""));else{const j=await r.json();if(j.msg)toast(j.msg)}}
function toggleMode(){mode=mode==="mon"?"tel":"mon";localStorage.setItem("zumode",mode);layout()}
function layout(){$("mon").classList.toggle("hide",mode!=="mon");$("tel").classList.toggle("hide",mode!=="tel");
 $("sw").classList.toggle("hide",!can("commuter"));$("sw").textContent=mode==="mon"?"Télécommande ›":"Monitor ›";render(true)}
let tabsKey="";
function render(force){if(!S)return;
 $("who").innerHTML=(mode==="mon"?"MONITOR":"TÉLÉCOMMANDE")+" · "+esc((S.projet||"").toUpperCase())+" · rôle <b>"+ROLES[S.role]+"</b>";
 const rc=$("rec");rc.textContent=S.rec>=0?"● REC "+hms(S.rec):"REC —";rc.className="pill "+(S.rec>=0?"live":"off");
 const lv=$("live");lv.textContent=S.live>=0?"LIVE "+hms(S.live):"HORS DIRECT";lv.className="pill "+(S.live>=0?"live":"off");
 const a=S.audio;const pct=d=>Math.max(0,Math.min(100,(d+60)/60*100))+"%";$("ml").style.height=pct(a.l);$("mr").style.height=pct(a.r);
 $("lufs").textContent=a.lufs>-70?a.lufs.toFixed(1).replace(".",","):"—";$("peak").textContent="crête "+(a.crete>-70?a.crete.toFixed(1).replace(".",",")+" dBFS":"—");
 $("mom").textContent=a.mom>-70?"momentané "+a.mom.toFixed(1).replace(".",",")+" LUFS":"";
 $("pvwimg").closest(".card").classList.toggle("hide",!S.pro);
 $("pvwnm").textContent=S.pvw||"";$("msg").textContent=S.msg||"Aucun message.";$("msgcard").style.opacity=S.msg?1:.6;
 $("tmsg").textContent=S.msg||"Aucun message.";$("tmsgcard").style.opacity=S.msg?1:.6;
 H("prod").innerHTML=[["Programme",S.pgm||"—"],["Transition",S.trans+" · "+(S.transMs/1000).toFixed(1).replace(".",",")+" s"],["Titre",S.titreOn?S.titreNom:"aucun"],["Logo",S.logoOn?"affiché":"masqué"],["Sources",S.sources.length]].map(x=>'<div class="kv"><span>'+x[0]+"</span><span>"+esc(x[1])+"</span></div>").join("");
 // onglets du Monitor
 const tk=mode+"|"+S.sources.map(s=>s.n).join("|");
 if(tk!==tabsKey||force){tabsKey=tk;const T=[["pgm","PROGRAM"],["pvw","PREVIEW"],["multi","MULTIVIEW"]].concat(S.sources.map((s,i)=>["s"+i,s.n]));
  $("tabs").innerHTML=mode==="mon"?T.map(t=>'<button class="tab'+(t[0]===view?" on":"")+'" data-v="'+t[0]+'">'+esc(t[1])+"</button>").join(""):"";
  $("tabs").querySelectorAll(".tab").forEach(b=>b.onclick=()=>{view=b.dataset.v;tabsKey="";render(true);buildMulti()});
  buildMulti()}
 const single=$("single");single.classList.toggle("hide",view==="multi");$("multi").classList.toggle("hide",view!=="multi");
 single.className="vid "+(view==="pgm"?"pgm":view==="pvw"?"pvw":"")+(view==="multi"?" hide":"");
 $("maintag").textContent=view==="pgm"?"PGM":view==="pvw"?"PVW":"";$("maintag").classList.toggle("hide",view!=="pgm"&&view!=="pvw");
 $("mainnm").textContent=view==="pgm"?S.pgm:view==="pvw"?S.pvw:(S.sources[+view.slice(1)]||{}).n||"";
 // télécommande
 $("tpvwnm").textContent=S.pvw||"";$("tpgmnm").textContent=S.pgm||"";
 $("transnm").textContent=S.trans+" "+(S.transMs/1000).toFixed(1).replace(".",",")+" s";
 document.querySelectorAll(".trans button").forEach(b=>b.disabled=!S.pro||!can("commuter"));$("transnm").textContent=S.pro?$("transnm").textContent:"mode Simple : touchez une source";
 $("srclabel").textContent=S.pro?"Sources → preview":"Sources → antenne (mode Simple)";
 const cams=S.sources.filter(s=>s.k!=="media");
 H("srcs").innerHTML=cams.map(s=>'<button class="b'+(s.n===S.pgm?" pg":s.n===S.pvw&&S.pro?" pv":"")+'" data-s="'+esc(s.n)+'"'+(can("commuter")?"":" disabled")+"><b>"+esc(s.n)+"</b><small>"+(s.n===S.pgm?"PGM":s.n===S.pvw&&S.pro?"PVW":s.k==="compo"?"Scène composée":"&nbsp;")+"</small></button>").join("")||'<span class="stat">Aucune caméra.</span>';
 $("srcs").querySelectorAll(".b").forEach(b=>b.onclick=()=>cmd("source",b.dataset.s));
 H("titles").innerHTML=S.titres.map((t,i)=>{const on=S.titreOn&&t.n===S.titreNom;return '<button class="b'+(on?" pg":"")+'" data-i="'+i+'"'+(can("titres")?"":" disabled")+"><b>"+esc(t.n)+"</b><small>"+(on?"À L'ANTENNE":esc(t.r))+"</small></button>"}).join("")
  +'<button class="b'+(S.logoOn?" pv":"")+'" id="logob"'+(can("titres")?"":" disabled")+"><b>Logo</b><small>"+(S.logoOn?"affiché":"masqué")+"</small></button>";
 $("titles").querySelectorAll("[data-i]").forEach(b=>b.onclick=()=>cmd("titre",b.dataset.i));$("logob").onclick=()=>cmd("logo");
 const med=S.sources.filter(s=>s.k==="media");
 H("medias").innerHTML=med.map(s=>'<button class="b'+(s.n===S.pgm?" pg":s.n===S.pvw&&S.pro?" pv":"")+'" data-s="'+esc(s.n)+'"'+(can("medias")?"":" disabled")+"><b>"+esc(s.n)+"</b><small>"+(s.d||"&nbsp;")+"</small></button>").join("")||'<span class="stat">Aucun média dans le projet.</span>';
 $("medias").querySelectorAll(".b").forEach(b=>b.onclick=()=>cmd("source",b.dataset.s));
 H("audio").innerHTML=S.sources.filter(s=>s.a).map(s=>'<button class="b'+(s.mute?" white":"")+'" data-s="'+esc(s.n)+'"'+(can("audio")?"":" disabled")+"><b>"+esc(s.n)+"</b><small>"+(s.mute?"MUET":"actif")+"</small></button>").join("")||'<span class="stat">Aucune voie.</span>';
 $("audio").querySelectorAll(".b").forEach(b=>b.onclick=()=>cmd("muet",b.dataset.s));
 H("prodbtns").innerHTML='<button class="b wide'+(S.rec>=0?" pg":"")+'" id="recb"'+(can("rec")?"":" disabled")+"><b>REC</b><small>"+(can("rec")?(S.rec>=0?"en cours":"arrêté"):"réservé au Réalisateur")+"</small></button>"
  +'<button class="b wide'+(S.live>=0?" pg":"")+'" id="liveb"'+(can("direct")?"":" disabled")+"><b>DIRECT</b><small>"+(can("direct")?(S.live>=0?"en cours":"arrêté"):"réservé au Réalisateur")+"</small></button>"
  +'<button class="b wide" id="ftbb"'+(can("commuter")?"":" disabled")+"><b>FONDU AU NOIR</b><small>"+(S.ftb?"actif":"&nbsp;")+"</small></button>";
 $("recb").onclick=()=>{if(confirm(S.rec>=0?"Arrêter l'enregistrement ?":"Démarrer l'enregistrement ?"))cmd("rec")};
 $("liveb").onclick=()=>{if(confirm(S.live>=0?"Arrêter le direct ?":"Lancer le direct ?"))cmd("direct")};$("ftbb").onclick=()=>cmd("noir")}
function buildMulti(){const m=$("multi");if(view!=="multi"||!S){m.innerHTML="";return}
 m.innerHTML=S.sources.map((s,i)=>'<div class="vid'+(s.n===S.pgm?" pgm":s.n===S.pvw?" pvw":"")+'"><img data-f="s'+i+'"><span class="nm">'+esc(s.n)+"</span></div>").join("");
 m.querySelectorAll("img").forEach(i=>feed(i,i.dataset.f,250))}
function start(){$("login").classList.add("hide");$("app").classList.remove("hide");
 fetch("/etat?k="+encodeURIComponent(K)).then(r=>r.json()).then(j=>{S=j;mode=localStorage.getItem("zumode")||(j.perms[j.role][1]>0?"tel":"mon");if(!(j.perms[j.role][1]>0))mode="mon";
  layout();feed($("mainimg"),()=>mode==="mon"&&view!=="multi"?view:null,120);feed($("pvwimg"),()=>mode==="mon"?"pvw":null,300);
  feed($("tpvw"),()=>mode==="tel"?"pvw":null,150);feed($("tpgm"),()=>mode==="tel"?"pgm":null,150);poll()})}
if(K)fetch("/etat?k="+encodeURIComponent(K)).then(r=>{if(r.ok)start();else{localStorage.removeItem("zuk");$("login").classList.remove("hide")}}).catch(()=>$("login").classList.remove("hide"));
else $("login").classList.remove("hide");
</script></body></html>)HTML";

std::string urlDecode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) {
            o += char(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else o += s[i];
    }
    return o;
}

std::string param(const std::string& query, const std::string& name) {
    size_t p = 0;
    while (p < query.size()) {
        size_t e = query.find('&', p);
        if (e == std::string::npos) e = query.size();
        const std::string kv = query.substr(p, e - p);
        const size_t eq = kv.find('=');
        if (kv.substr(0, eq) == name) return eq == std::string::npos ? std::string() : urlDecode(kv.substr(eq + 1));
        p = e + 1;
    }
    return {};
}

void sendAll(SOCKET s, const char* p, size_t n) {
    while (n) {
        const int k = send(s, p, int(std::min<size_t>(n, 1 << 20)), 0);
        if (k <= 0) return;
        p += k;
        n -= size_t(k);
    }
}

void respond(SOCKET s, int code, const char* type, const void* body, size_t n) {
    const char* txt = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 429 ? "Too Many Requests" : "Service Unavailable";
    char h[256];
    const int k = std::snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                                code, txt, type, n);
    sendAll(s, h, size_t(k));
    if (n) sendAll(s, static_cast<const char*>(body), n);
}

void respond(SOCKET s, int code, const char* type, const std::string& body) { respond(s, code, type, body.data(), body.size()); }

bool encodeJpeg(const std::vector<uint8_t>& bgr, int w, int h, std::vector<uint8_t>& out) {
    ComPtr<IWICImagingFactory> f;
    ComPtr<IStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    ComPtr<IPropertyBag2> props;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st)) || FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) ||
        FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&fr, &props)))
        return false;
    PROPBAG2 opt{};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R4;
    v.fltVal = 0.72f;
    props->Write(1, &opt, &v);
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(fr->Initialize(props.Get())) || FAILED(fr->SetSize(UINT(w), UINT(h))) || FAILED(fr->SetPixelFormat(&pf)) || pf != GUID_WICPixelFormat24bppBGR ||
        FAILED(fr->WritePixels(UINT(h), UINT(w * 3), UINT(bgr.size()), const_cast<BYTE*>(bgr.data()))) || FAILED(fr->Commit()) || FAILED(enc->Commit()))
        return false;
    HGLOBAL hg = nullptr;
    STATSTG ss{};
    if (FAILED(GetHGlobalFromStream(st.Get(), &hg)) || FAILED(st->Stat(&ss, STATFLAG_NONAME))) return false;
    const void* p = GlobalLock(hg);
    if (!p) return false;
    out.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + size_t(ss.cbSize.QuadPart));
    GlobalUnlock(hg);
    return true;
}

// Essais de code ratés par adresse : au-delà de 8 en une minute, l'adresse attend une minute.
std::mutex gFailMu;
std::map<std::string, std::pair<int, std::chrono::steady_clock::time_point>> gFails;

}  // namespace

bool RemoteServer::start(int port) {
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(u_short(port));
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 16) != 0) {
        closesocket(s);
        return false;
    }
    listen_ = uintptr_t(s);
    port_ = port;
    running_ = true;
    thread_ = std::thread([this] { loop(); });
    return true;
}

void RemoteServer::stop() {
    if (!running_) return;
    running_ = false;
    closesocket(SOCKET(listen_));
    if (thread_.joinable()) thread_.join();
    for (int i = 0; i < 100 && active_ > 0; ++i) Sleep(20);
}

void RemoteServer::setCode(int role, const std::string& code) {
    std::lock_guard<std::mutex> lk(mu_);
    if (role >= 0 && role < 4) codes_[role] = code;
}

std::string RemoteServer::code(int role) {
    std::lock_guard<std::mutex> lk(mu_);
    return role >= 0 && role < 4 ? codes_[role] : std::string();
}

int RemoteServer::roleOf(const std::string& code) {
    if (code.empty()) return -1;
    std::lock_guard<std::mutex> lk(mu_);
    for (int r = 0; r < 4; ++r) if (!codes_[r].empty() && codes_[r] == code) return r;
    return -1;
}

void RemoteServer::setState(std::string json) {
    std::lock_guard<std::mutex> lk(mu_);
    state_ = std::move(json);
}

void RemoteServer::setFrame(const std::string& feed, const uint8_t* bgra, int w, int h, int pitch) {
    std::vector<uint8_t> bgr(size_t(w) * size_t(h) * 3);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = bgra + size_t(y) * size_t(pitch);
        uint8_t* d = bgr.data() + size_t(y) * size_t(w) * 3;
        for (int x = 0; x < w; ++x) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d += 3; s += 4; }
    }
    std::lock_guard<std::mutex> lk(mu_);
    Feed& f = feeds_[feed];
    f.bgr = std::move(bgr);
    f.w = w;
    f.h = h;
    ++f.seq;
}

std::vector<std::string> RemoteServer::wantedFeeds() {
    std::vector<std::string> v;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& [k, f] : feeds_) if (now - f.wanted < std::chrono::seconds(3)) v.push_back(k);
    return v;
}

std::vector<RemoteServer::Command> RemoteServer::takeCommands() {
    std::lock_guard<std::mutex> lk(mu_);
    return std::exchange(cmds_, {});
}

std::vector<RemoteServer::Client> RemoteServer::clients() {
    std::vector<Client> v;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (now - it->second.seen > std::chrono::seconds(10)) it = clients_.erase(it);
        else { v.push_back(it->second); ++it; }
    }
    return v;
}

void RemoteServer::loop() {
    while (running_) {
        sockaddr_in a{};
        int al = sizeof a;
        SOCKET c = accept(SOCKET(listen_), reinterpret_cast<sockaddr*>(&a), &al);
        if (c == INVALID_SOCKET) { if (!running_) break; Sleep(50); continue; }
        if (active_ >= 32) { closesocket(c); continue; }
        char ip[64] = {};
        inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
        ++active_;
        std::thread([this, c, s = std::string(ip)] {
            serve(uintptr_t(c), s);
            closesocket(c);
            --active_;
        }).detach();
    }
}

void RemoteServer::serve(uintptr_t sock, std::string ip) {
    const SOCKET s = SOCKET(sock);
    DWORD to = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
    std::string req;
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
        const int k = recv(s, buf, sizeof buf, 0);
        if (k <= 0) return;
        req.append(buf, size_t(k));
    }
    const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return;
    const std::string method = req.substr(0, sp1), target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = target.find('?');
    const std::string path = target.substr(0, q), query = q == std::string::npos ? std::string() : target.substr(q + 1);
    if (method != "GET") { respond(s, 404, "text/plain", std::string("?")); return; }
    if (path == "/" || path == "/monitor" || path == "/telecommande") { respond(s, 200, "text/html; charset=utf-8", kPage, std::strlen(kPage)); return; }
    if (path == "/favicon.ico") { respond(s, 404, "text/plain", std::string()); return; }

    // tout le reste demande un code valide
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(gFailMu);
        auto& f = gFails[ip];
        if (now - f.second > std::chrono::minutes(1)) f = {0, now};
        if (f.first >= 8) { respond(s, 429, "application/json", std::string("{\"msg\":\"trop d'essais\"}")); return; }
    }
    const int role = roleOf(param(query, "k"));
    if (role < 0) {
        std::lock_guard<std::mutex> lk(gFailMu);
        ++gFails[ip].first;
        respond(s, 403, "application/json", std::string("{\"msg\":\"code refusé\"}"));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        Client& c = clients_[ip + "#" + std::to_string(role)];
        c.ip = ip;
        c.role = role;
        c.seen = now;
    }
    if (path == "/etat") {
        std::string st;
        { std::lock_guard<std::mutex> lk(mu_); st = state_; }
        if (st.size() > 2) st = "{\"role\":" + std::to_string(role) + "," + st.substr(1);
        respond(s, 200, "application/json; charset=utf-8", st);
        return;
    }
    if (path == "/cmd") {
        std::lock_guard<std::mutex> lk(mu_);
        cmds_.push_back({role, param(query, "a"), param(query, "s"), ip});
        if (cmds_.size() > 64) cmds_.erase(cmds_.begin());
        respond(s, 200, "application/json", std::string("{\"ok\":true}"));
        return;
    }
    if (path.rfind("/img/", 0) == 0 && path.size() > 9 && path.substr(path.size() - 4) == ".jpg") {
        const std::string name = path.substr(5, path.size() - 9);
        std::vector<uint8_t> bgr, jpeg;
        int w = 0, h = 0;
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            Feed& f = feeds_[name];
            f.wanted = now;
            if (f.seq == 0) { respond(s, 503, "text/plain", std::string("image en préparation")); return; }
            if (f.jpegSeq == f.seq) jpeg = f.jpeg;
            else { bgr = f.bgr; w = f.w; h = f.h; seq = f.seq; }
        }
        if (jpeg.empty()) {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool ok = encodeJpeg(bgr, w, h, jpeg);
            CoUninitialize();
            if (!ok) { respond(s, 503, "text/plain", std::string("encodage impossible")); return; }
            std::lock_guard<std::mutex> lk(mu_);
            Feed& f = feeds_[name];
            if (f.seq == seq) { f.jpeg = jpeg; f.jpegSeq = seq; }
        }
        respond(s, 200, "image/jpeg", jpeg.data(), jpeg.size());
        return;
    }
    respond(s, 404, "text/plain", std::string("?"));
}

}  // namespace zu
