/*
 * serve.c -- llmchat --serve: a chat page and a small HTTP API, so a phone
 * on the same network can chat with the model this device runs.
 *
 *   GET  /              the chat page (one self-contained HTML file)
 *   GET  /api/status    {"name":..., "model":..., ...}
 *   POST /api/chat?sid=S&new=0|1
 *                       body: the message (UTF-8 text). The reply streams
 *                       back as plain text while it is generated; after it
 *                       comes one 0x1E byte and a JSON object with the
 *                       reply's token count and speed. A new sid (another
 *                       phone, or "new chat") starts a new conversation.
 *
 * One process, one model, one reply at a time: while a reply is generated,
 * other requests wait in the listen queue. Sockets are non-blocking, and a
 * connection that sends nothing (browsers open spare ones) is dropped after
 * IDLE_MS, so it can never stall the others.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "llm.h"

#define MAX_CONN     8
#define REQ_MAX      (16 * 1024)
/* a message, or a saved chat's recent turns and a message (0x1F-framed,
 * main.c serve_turn); each turn is cut to main.c's 1024-byte line */
#define BODY_MAX     12000
#define IDLE_MS      10000
#define SEND_WAIT_MS 15000     /* a phone that stops reading for this long is gone */

typedef struct {
	int fd;
	uint64_t since;
	int have;
	char buf[REQ_MAX + 1];
} Conn;

static Conn g_conn[MAX_CONN];
static int g_stream_fd = -1;     /* the reply being streamed, -1 outside a reply */
static int g_stream_ok;
int g_serve_web;   /* this message asked for a web lookup (?web=1) */
char g_serve_client[40];

/* phones that use the page: a random id each page keeps in localStorage
 * (?c=), the device type from its User-Agent, last seen, messages sent */
#define MAX_CLIENTS 16
#define CLIENT_ACTIVE_MS 45000   /* the page polls every 10 s while open */
typedef struct {
	char id[40];
	char kind[28];
	uint64_t first_ms, last_ms;
	uint32_t msgs;
} Client;
static Client g_cli[MAX_CLIENTS];
static char g_sid[40];

static const char k_page[] =
	"<!doctype html><html><head><meta charset='utf-8'>\n"
	"<meta name='viewport' content='width=device-width,initial-scale=1,viewport-fit=cover'>\n"
	"<title>Xeneva AI</title><style>\n"
	":root{--bg:#f4f1ea;--fg:#1d1b18;--mut:#6b665d;--me:#1f4e5f;--meFg:#fff;--ai:#fff;--line:#ddd6c8}\n"
	"@media(prefers-color-scheme:dark){:root{--bg:#15171a;--fg:#e9e6df;--mut:#9a958b;--me:#2f6f86;--ai:#22262b;--line:#30353b}}\n"
	"*{box-sizing:border-box}html,body{height:100%;margin:0}\n"
	"body{background:var(--bg);color:var(--fg);font:16px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif;display:flex;flex-direction:column}\n"
	"header{padding:calc(10px + env(safe-area-inset-top)) 12px 10px;border-bottom:1px solid var(--line);display:flex;align-items:center;gap:8px}\n"
	"header b{font-size:17px}#dev{color:var(--mut);font-size:13px;flex:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n"
	"button{font:inherit;border:0;border-radius:10px;padding:8px 14px;background:var(--me);color:var(--meFg)}\n"
	"button:disabled{opacity:.45}.ghost{background:transparent;color:var(--me);border:1px solid var(--line)}\n"
	"#menu{padding:6px 10px;font-size:18px;line-height:1}\n"
	"#runbar{display:flex;align-items:center;gap:8px;padding:6px 12px;border-bottom:1px solid var(--line);font-size:13px;color:var(--mut);flex-wrap:wrap}\n"
	"#runbar select{font:inherit;border:1px solid var(--line);border-radius:8px;padding:3px 6px;background:var(--ai);color:var(--fg)}\n"
	"#runbar button{padding:3px 10px;font-size:13px}\n"
	"#where{flex:1;min-width:40%;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n"
	"#log{flex:1;overflow-y:auto;padding:14px 12px 4px}\n"
	".msg{max-width:86%;padding:9px 13px;border-radius:14px;margin:6px 0;white-space:pre-wrap;overflow-wrap:anywhere}\n"
	".msg pre{font:13px/1.4 ui-monospace,Menlo,monospace;white-space:pre;overflow-x:auto;background:#8881;padding:8px 10px;border-radius:8px;margin:4px 0}"
	".msg code{font:.9em ui-monospace,Menlo,monospace;background:#8882;padding:0 4px;border-radius:4px}.msg .h{font-weight:700;margin:6px 0 2px}"
	".msg hr{border:0;border-top:1px solid var(--line);margin:8px 0}.msg .q{border-left:3px solid var(--line);padding-left:8px;color:var(--mut)}"
	".msg a{color:inherit;text-decoration:underline}.msg img{display:block;max-width:100%;max-height:60vh;border-radius:10px;margin:6px 0}\n"
	".me{margin-left:auto;background:var(--me);color:var(--meFg);border-bottom-right-radius:4px}\n"
	".ai{background:var(--ai);border:1px solid var(--line);border-bottom-left-radius:4px}\n"
	".meta{color:var(--mut);font-size:12px;margin:0 0 10px 4px}\n"
	".hint{color:var(--mut);text-align:center;margin-top:30vh;padding:0 20px}\n"
	"form{display:flex;gap:8px;padding:10px 12px calc(10px + env(safe-area-inset-bottom));border-top:1px solid var(--line)}\n"
	"textarea{flex:1;font:inherit;resize:none;border:1px solid var(--line);border-radius:12px;padding:9px 12px;background:var(--ai);color:var(--fg);max-height:30vh}\n"
	"#side{position:fixed;inset:0 auto 0 0;width:min(320px,82vw);background:var(--bg);border-right:1px solid var(--line);transform:translateX(-102%);transition:transform .2s;z-index:2;display:flex;flex-direction:column;padding-top:env(safe-area-inset-top)}\n"
	"#side.open{transform:none}#shade{position:fixed;inset:0;background:#0006;z-index:1}\n"
	"#side h3{margin:14px 14px 8px;font-size:15px}#list{overflow-y:auto;flex:1}\n"
	".item{display:flex;align-items:center;gap:6px;padding:10px 8px 10px 14px;border-bottom:1px solid var(--line)}\n"
	".item span{flex:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;cursor:pointer}.item.on span{font-weight:600}\n"
	".del{background:transparent;color:var(--mut);padding:2px 8px}\n"
	".typing{display:inline-flex;align-items:center;gap:5px;color:var(--mut);font-size:13px}.typing i{width:7px;height:7px;border-radius:50%;background:var(--mut);animation:bob 1.2s infinite ease-in-out}\n"
	".typing i:nth-child(2){animation-delay:.15s}.typing i:nth-child(3){animation-delay:.3s}.typing span{margin-left:6px}\n"
	"@keyframes bob{0%,60%,100%{transform:translateY(0);opacity:.35}30%{transform:translateY(-5px);opacity:1}}\n"
	".gen::after{content:'';display:inline-block;width:.45em;height:1em;margin-left:2px;vertical-align:-2px;background:currentColor;opacity:.55;animation:blink 1s steps(2) infinite}\n"
	"@keyframes blink{50%{opacity:0}}\n"
	"@media(prefers-reduced-motion:reduce){.typing i,.gen::after{animation:none}}\n"
	"</style></head><body>\n"
	"<div id='shade' hidden></div>\n"
	"<div id='side'><h3>Chats <small style='font-weight:400;color:var(--mut)'>(saved on this phone)</small></h3><div id='me' style='margin:0 14px 8px;font-size:12px;color:var(--mut)'></div><div id='list'></div></div>\n"
	"<header><button id='menu' class='ghost' type='button' aria-label='Chats'>&#9776;</button><b>Xeneva AI</b><span id='dev'>connecting...</span><button id='new' class='ghost' type='button'>New chat</button></header>\n"
	"<div id='runbar'>Run on <select id='run'><option value='auto'>Auto</option><option value='split'>Split across devices</option><option value='local'>This device only</option><option value='remote'>Other device only</option></select><button id='addp' class='ghost' type='button'>Add device</button><button id='web' class='ghost' type='button' title='Look the question up on Wikipedia first'>Web: off</button><span id='where'></span></div>\n"
	"<div id='log'></div>\n"
	"<form id='f'><textarea id='in' rows='1' placeholder='Message' enterkeyhint='send'></textarea><button id='go'>Send</button></form>\n"
	"<script>\n"
	"const $=s=>document.querySelector(s),K='xeneva_chats';\n"
	"let chats={},cur='',sid='',fresh=1,busy=false,cid='',web=false;\n"
	"function uuid(){const b=new Uint8Array(16);crypto.getRandomValues(b);b[6]=b[6]&15|64;b[8]=b[8]&63|128;const h=[...b].map(x=>x.toString(16).padStart(2,'0')).join('');return h.slice(0,8)+'-'+h.slice(8,12)+'-'+h.slice(12,16)+'-'+h.slice(16,20)+'-'+h.slice(20);}\n"
	"try{cid=localStorage.getItem('xeneva_cid')||'';}catch(e){}if(!cid){cid=uuid();try{localStorage.setItem('xeneva_cid',cid);}catch(e){}}\n"
	"try{chats=JSON.parse(localStorage.getItem(K)||'{}')||{};}catch(e){chats={};}\n"
	"function save(){try{localStorage.setItem(K,JSON.stringify(chats));}catch(e){}}\n"
	"function nid(){return Date.now().toString(36)+Math.random().toString(36).slice(2,6);}\n"
	"/* a reply's markdown, built as DOM nodes (never innerHTML): code, headings, lists, rules, bold, italic,\n"
	" * links and images (http(s) and data:image only). live=1 while streaming: images stay links (no reload flicker) */\n"
	"function link(u,t){const a=document.createElement('a');a.href=u;a.target='_blank';a.rel='noopener noreferrer';a.textContent=t;return a;}\n"
	"function el(tag,cls){const e=document.createElement(tag);if(cls)e.className=cls;return e;}\n"
	"const IRE=/`([^`\\n]+)`|!\\[([^\\]]*)\\]\\((\\S+?)\\)|\\[([^\\]]+)\\]\\((\\S+?)\\)|(https?:\\/\\/[^\\s<>()]+)|\\*\\*\\*(?=\\S)(.+?)(?<=\\S)\\*\\*\\*|\\*\\*(?=\\S)(.+?)(?<=\\S)\\*\\*|(?<!\\w)__(?=\\S)(.+?)(?<=\\S)__(?!\\w)|\\*(?=[^\\s*])(.+?)(?<=[^\\s*])\\*|(?<!\\w)_(?=[^\\s_])(.+?)(?<=[^\\s_])_(?!\\w)/g;\n"
	"function inl(d,t,live){const re=new RegExp(IRE.source,'g');let i=0,m;\n"
	"while((m=re.exec(t))){if(m.index>i)d.append(t.slice(i,m.index));i=re.lastIndex;\n"
	"if(m[1]!==undefined){const c=el('code');c.textContent=m[1];d.append(c);continue;}\n"
	"const em=m[7]!==undefined?['b','i']:m[8]!==undefined||m[9]!==undefined?['b']:m[10]!==undefined||m[11]!==undefined?['i']:null;\n"
	"if(em){let o=el(em[0]),w=o;if(em[1]){w=el(em[1]);o.append(w);}inl(w,m[7]||m[8]||m[9]||m[10]||m[11],live);d.append(o);continue;}\n"
	"let u=m[3]||m[5]||m[6],tail='';\n"
	"if(m[6]){const q=u.match(/[.,;:!?'\"]+$/);if(q){tail=q[0];u=u.slice(0,-tail.length);}}\n"
	"const img=m[2]!==undefined?/^(https?:\\/\\/|data:image\\/)/i.test(u):(!!m[6]&&/\\.(png|jpe?g|gif|webp|svg|bmp)(\\?\\S*)?$/i.test(u));\n"
	"if(!img&&!/^https?:\\/\\//i.test(u)){d.append(m[0]);continue;}\n"
	"if(img&&!live){const alt=m[2]||'',a=link(u,''),im=el('img');im.src=u;im.alt=alt;\n"
	"im.onerror=()=>a.replaceWith(link(u,alt||u));a.append(im);d.append(a);}else d.append(link(u,m[4]||m[2]||u));if(tail)d.append(tail);}\n"
	"if(i<t.length)d.append(t.slice(i));}\n"
	"function fmt(d,t,live){d.textContent='';const L=t.split('\\n');let pre=null;\n"
	"for(let i=0;i<L.length;i++){let s=L[i],m;const nl=i<L.length-1;\n"
	"if(/^\\s*```/.test(s)){if(pre){d.append(pre);pre=null;}else pre=el('pre');continue;}\n"
	"if(pre){pre.textContent+=(pre.textContent?'\\n':'')+s;continue;}\n"
	"if(/^\\s*([-*_])(\\s*\\1){2,}\\s*$/.test(s)){d.append(el('hr'));continue;}\n"
	"if((m=s.match(/^\\s*#{1,6}\\s+(.*)$/))){const h=el('div','h');inl(h,m[1].replace(/\\s*#+\\s*$/,''),live);d.append(h);continue;}\n"
	"if((m=s.match(/^(\\s*)[-*+]\\s+(.*)$/)))s=m[1]+'• '+m[2];\n"
	"else if((m=s.match(/^\\s*>\\s?(.*)$/))){const q=el('div','q');inl(q,m[1],live);d.append(q);continue;}\n"
	"inl(d,s,live);if(nl)d.append('\\n');}\n"
	"if(pre)d.append(pre);}\n"
	"function add(c,t){const h=$('#hint');if(h)h.remove();const d=document.createElement('div');d.className='msg '+c;fmt(d,t);$('#log').appendChild(d);d.scrollIntoView({block:'end'});return d;}\n"
	"function meta(d,t){const m=document.createElement('div');m.className='meta';m.textContent=t;d.after(m);m.scrollIntoView({block:'end'});}\n"
	"function hint(){$('#log').innerHTML=\"<div class='hint' id='hint'>Ask anything. The model runs on your XenevaOS devices; nothing leaves your network.</div>\";}\n"
	"function render(){$('#log').innerHTML='';const c=chats[cur];if(!c||!c.m.length)hint();else for(const x of c.m){const d=add(x.r,x.t);if(x.s)meta(d,x.s);}list();}\n"
	"function list(){const s=$('#list');s.innerHTML='';Object.entries(chats).sort((a,b)=>b[1].u-a[1].u).forEach(([id,c])=>{if(!c.m.length)return;\n"
	"const r=document.createElement('div');r.className='item'+(id===cur?' on':'');const t=document.createElement('span');t.textContent=c.t;\n"
	"t.onclick=()=>{if(busy)return;cur=id;sid=nid();fresh=1;render();side(false);};const x=document.createElement('button');x.className='del';x.textContent='✕';\n"
	"x.onclick=e=>{e.stopPropagation();delete chats[id];save();if(id===cur)newChat();else list();};r.append(t,x);s.appendChild(r);});\n"
	"if(!s.children.length)s.innerHTML=\"<div class='item'><span style='color:var(--mut)'>No saved chats yet</span></div>\";}\n"
	"function side(o){$('#side').classList.toggle('open',o);$('#shade').hidden=!o;if(o)list();}\n"
	"function newChat(){cur=nid();chats[cur]={t:'New chat',m:[],u:Date.now()};sid=cur;fresh=1;render();}\n"
	"/* a reopened chat starts a new conversation on the device: its recent turns go first */\n"
	"function withHistory(c,t){let p=[],n=0;for(let i=c.m.length-1;i>=0;i--){const x=c.m[i];const s=(x.r==='me'?'\\x1fU':'\\x1fA')+x.t.slice(0,1000);if(n+s.length>2400)break;p.unshift(s);n+=s.length;}\n"
	"while(p.length&&p[0][1]!=='U')p.shift();return p.join('')+'\\x1fU'+t;}\n"
	"function show(j){$('#dev').textContent=j.name+' · '+j.model;if(j.run)$('#run').value=j.run;\n"
	"$('#run').options[2].text='Only '+j.name;$('#run').options[3].text='Only '+((j.peers||'').split(/[ ,(]/)[0]||'the other device');\n"
	"$('#where').textContent=(j.where||'')+(j.peers?'  ·  nearby: '+j.peers:(j.run==='split'?'  ·  no other device found yet: Add device':''))+(j.clients>1?'  ·  '+j.clients+' phones connected':'');$('#where').title=j.plan||'';}\n"
	"async function status(){try{show(await (await fetch('/api/status?c='+cid)).json());}catch(e){$('#dev').textContent='offline';}}\n"
	"async function send(){const t=$('#in').value.trim();if(!t||busy)return;busy=true;$('#go').disabled=true;$('#in').value='';\n"
	"const c=chats[cur];const body=(fresh&&c.m.length)?withHistory(c,t):t;c.m.push({r:'me',t:t});if(c.t==='New chat')c.t=t.slice(0,40);c.u=Date.now();save();\n"
	"add('me',t);const d=add('ai','');let txt='',tail=null,st='';\n"
	"/* until the first word: bouncing dots and the seconds spent (reading the message, a web lookup); then a cursor */\n"
	"const t0=Date.now(),w=document.createElement('span');w.className='typing';w.innerHTML='<i></i><i></i><i></i><span></span>';d.append(w);\n"
	"const lbl=()=>{w.lastChild.textContent=(web?'searching & thinking':'thinking')+' '+Math.round((Date.now()-t0)/1000)+' s';};lbl();const tick=setInterval(lbl,1000);\n"
	"try{const r=await fetch('/api/chat?c='+cid+'&web='+(web?1:0)+'&sid='+sid+'&new='+fresh,{method:'POST',body:body});fresh=0;\n"
	"if(!r.ok){txt='['+r.status+'] '+await r.text();clearInterval(tick);d.textContent=txt;}else{const rd=r.body.getReader(),dec=new TextDecoder();\n"
	"for(;;){const x=await rd.read();if(x.done)break;const s=dec.decode(x.value,{stream:true});if(tail!==null){tail+=s;continue;}\n"
	"const k=s.indexOf('\\x1e');if(k>=0){txt+=s.slice(0,k);tail=s.slice(k+1);}else txt+=s;if(txt){clearInterval(tick);d.classList.add('gen');fmt(d,txt,1);}d.scrollIntoView({block:'end'});}\n"
	"clearInterval(tick);d.classList.remove('gen');fmt(d,txt);if(tail){try{const j=JSON.parse(tail);st=j.tokens+' tokens · '+j.tps+' tok/s · '+j.where;meta(d,st);show(j);}catch(e){}}}}\n"
	"catch(e){txt+=' [connection lost]';d.textContent=txt;fresh=1;}\n"
	"clearInterval(tick);d.classList.remove('gen');if(!txt)d.textContent='(no reply)';\n"
	"c.m.push({r:'ai',t:txt,s:st});c.u=Date.now();save();busy=false;$('#go').disabled=false;}\n"
	"$('#f').onsubmit=e=>{e.preventDefault();send();};\n"
	"$('#in').onkeydown=e=>{if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();send();}};\n"
	"$('#new').onclick=()=>{if(!busy)newChat();};$('#menu').onclick=()=>side(true);$('#shade').onclick=()=>side(false);\n"
	"$('#run').onchange=async()=>{if(busy){status();return;}busy=true;$('#go').disabled=true;$('#run').disabled=true;$('#where').textContent='loading the model…';\n"
	"try{const j=await (await fetch('/api/run?c='+cid+'&m='+$('#run').value,{method:'POST'})).json();show(j.status);meta(add('ai',(j.ok?'':'Could not change: ')+j.msg),'where the model runs');sid=nid();fresh=1;}\n"
	"catch(e){$('#where').textContent='no answer';}busy=false;$('#go').disabled=false;$('#run').disabled=false;};\n"
	"$('#addp').onclick=async()=>{if(busy)return;const ip=prompt('Address of the other device (shown on its screen), for example 192.168.0.12');if(!ip)return;\n"
	"busy=true;$('#where').textContent='connecting to '+ip.trim()+'…';\n"
	"try{const j=await (await fetch('/api/peer?c='+cid+'&ip='+encodeURIComponent(ip.trim()),{method:'POST'})).json();show(j.status);meta(add('ai',j.msg),'devices');sid=nid();fresh=1;}\n"
	"catch(e){$('#where').textContent='no answer';}busy=false;};\n"
	"$('#me').textContent='This phone: '+cid.slice(0,8);\n"
	"try{web=localStorage.getItem('xeneva_web')==='1';}catch(e){}\n"
	"function webShow(){$('#web').textContent='Web: '+(web?'on':'off');$('#web').style.background=web?'var(--me)':'';$('#web').style.color=web?'var(--meFg)':'';}\n"
	"$('#web').onclick=()=>{web=!web;try{localStorage.setItem('xeneva_web',web?'1':'0');}catch(e){}webShow();};webShow();\n"
	"newChat();status();setInterval(()=>{if(!busy)status();},10000);\n"
	"</script></body></html>\n";

/* write all of buf, waiting while the socket is full; 0 when the peer is gone */
static int send_all(int fd, const char* buf, size_t n) {
	uint64_t t0 = plat_us();
	while (n) {
		long r = plat_tcp_send(fd, buf, n);
		if (r == PLAT_AGAIN) {
			if (plat_us() - t0 > (uint64_t)SEND_WAIT_MS * 1000u)
				return 0;
			plat_sleep_ms(2);
			continue;
		}
		if (r <= 0)
			return 0;
		buf += r;
		n -= (size_t)r;
		t0 = plat_us();
	}
	return 1;
}

static void respond(int fd, const char* status, const char* type, const char* body, size_t len) {
	char h[256];
	int k = snprintf(h, sizeof(h),
		"HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\n"
		"Connection: close\r\n\r\n",
		status, type, (unsigned)len);
	if (send_all(fd, h, (size_t)k) && len)
		send_all(fd, body, len);
}

int serve_token(const char* buf, size_t n) {
	if (g_stream_fd < 0)
		return 1;
	if (g_stream_ok && n)
		g_stream_ok = send_all(g_stream_fd, buf, n);
	return g_stream_ok;
}

/* "a=1&b=2": the value of key, copied into out; 0 if absent */
static int query_get(const char* q, const char* key, char* out, int cap) {
	size_t kl = strlen(key);
	while (q && *q) {
		if (!strncmp(q, key, kl) && q[kl] == '=') {
			q += kl + 1;
			int i = 0;
			while (*q && *q != '&' && i + 1 < cap) {
				char ch = *q++;
				if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
					out[i++] = ch;   /* ids only: nothing that needs decoding */
			}
			out[i] = 0;
			return 1;
		}
		q = strchr(q, '&');
		if (q)
			q++;
	}
	return 0;
}

static void json_str(char* out, int cap, const char* s) {
	int o = 0;
	for (; *s && o + 7 < cap; s++) {
		unsigned char ch = (unsigned char)*s;
		if (ch == '"' || ch == '\\') {
			out[o++] = '\\';
			out[o++] = (char)ch;
		} else if (ch < 0x20) {
			o += snprintf(out + o, (size_t)(cap - o), "\\u%04x", ch);
		} else {
			out[o++] = (char)ch;
		}
	}
	out[o] = 0;
}

static uint64_t now_ms(void) { return plat_us() / 1000; }

/* "Android Chrome", "iPhone Safari", ... from a User-Agent header */
static void ua_kind(const char* req, char* out, int cap) {
	const char* ua = strstr(req, "User-Agent:");
	if (!ua)
		ua = strstr(req, "user-agent:");
	const char* end = ua ? strstr(ua, "\r\n") : NULL;
	char u[256] = "";
	if (ua && end) {
		int n = (int)(end - ua);
		if (n > (int)sizeof(u) - 1)
			n = (int)sizeof(u) - 1;
		memcpy(u, (void*)(uintptr_t)ua, (size_t)n);   /* XEClib: non-const src */
		u[n] = 0;
	}
	const char* os = strstr(u, "Android") ? "Android" : strstr(u, "iPhone") ? "iPhone" : strstr(u, "iPad") ? "iPad"
		: strstr(u, "Windows") ? "Windows" : strstr(u, "Mac OS") ? "Mac" : strstr(u, "Linux") ? "Linux" : "device";
	const char* br = strstr(u, "Edg/") ? "Edge" : strstr(u, "Firefox") ? "Firefox" : strstr(u, "SamsungBrowser") ? "Samsung"
		: strstr(u, "Chrome") ? "Chrome" : strstr(u, "Safari") ? "Safari" : "";
	snprintf(out, (size_t)cap, "%s%s%s", os, br[0] ? " " : "", br);
}

/* record a request from page `id` (hex and dashes only); returns its slot */
static Client* client_touch(const char* id, const char* req) {
	int n = 0;
	for (; id[n]; n++)
		if (!((id[n] >= '0' && id[n] <= '9') || (id[n] >= 'a' && id[n] <= 'f') || id[n] == '-') || n >= 39)
			return NULL;
	if (n < 8)
		return NULL;
	uint64_t now = now_ms();
	Client* c = NULL;
	for (int i = 0; i < MAX_CLIENTS && !c; i++)
		if (!strcmp(g_cli[i].id, id))
			c = &g_cli[i];
	if (!c) {
		/* a free slot, else the one seen longest ago */
		c = &g_cli[0];
		for (int i = 0; i < MAX_CLIENTS; i++) {
			if (!g_cli[i].id[0]) {
				c = &g_cli[i];
				break;
			}
			if (g_cli[i].last_ms < c->last_ms)
				c = &g_cli[i];
		}
		memset(c, 0, sizeof(*c));
		snprintf(c->id, sizeof(c->id), "%s", id);
		c->first_ms = now;
		ua_kind(req, c->kind, (int)sizeof(c->kind));
		out_printf("[serve] new device %.8s (%s)\n", c->id, c->kind);
	}
	c->last_ms = now;
	return c;
}

/* ,"clients":N,"devices":[...],"dlist":"id kind msgs|..." (dlist: for aipool) */
static int clients_json(char* out, int cap) {
	uint64_t now = now_ms();
	int n = 0, k = 0, active = 0;
	char list[512] = "";
	k = snprintf(out, (size_t)cap, ",\"devices\":[");
	for (int i = 0; i < MAX_CLIENTS; i++) {
		const Client* c = &g_cli[i];
		if (!c->id[0] || now - c->last_ms > CLIENT_ACTIVE_MS)
			continue;
		active++;
		if (k < cap - 120)
			k += snprintf(out + k, (size_t)(cap - k), "%s{\"id\":\"%.8s\",\"kind\":\"%s\",\"msgs\":%u,\"ago\":%llu}",
				n++ ? "," : "", c->id, c->kind, c->msgs, (unsigned long long)((now - c->last_ms) / 1000));
		int l = (int)strlen(list);
		if (l < (int)sizeof(list) - 48)
			snprintf(list + l, sizeof(list) - (size_t)l, "%s%.8s %s %u", l ? "|" : "", c->id, c->kind, c->msgs);
	}
	k += snprintf(out + k, (size_t)(cap - k), "],\"clients\":%d,\"dlist\":\"%s\"", active, list);
	return k;
}

static int status_json(const ServeHooks* h, char* out, int cap) {
	char name[96], fields[1536];
	json_str(name, (int)sizeof(name), h->name);
	fields[0] = 0;
	if (h->status)
		h->status(h->ctx, fields, (int)sizeof(fields));
	char cl[1200];
	clients_json(cl, (int)sizeof(cl));
	return snprintf(out, (size_t)cap, "{\"name\":\"%s\"%s%s%s}", name, fields[0] ? "," : "", fields, cl);
}

static void handle_chat(int fd, const ServeHooks* h, const char* query, char* body) {
	char sid[sizeof(g_sid)] = "", isnew[4] = "0", web[4] = "0";
	query_get(query, "sid", sid, (int)sizeof(sid));
	query_get(query, "web", web, (int)sizeof(web));
	query_get(query, "new", isnew, (int)sizeof(isnew));
	int fresh = isnew[0] == '1' || strcmp(sid, g_sid) != 0;
	snprintf(g_sid, sizeof(g_sid), "%s", sid);
	static const char head[] =
		"HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n"
		"X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
	if (!send_all(fd, head, sizeof(head) - 1))
		return;
	g_stream_fd = fd;
	g_stream_ok = 1;
	uint64_t t0 = plat_us();
	g_serve_web = web[0] == '1';
	int r = h->turn(h->ctx, body, fresh);
	g_serve_web = 0;
	g_stream_fd = -1;
	if (!g_stream_ok) {
		out_printf("[serve] the phone went away mid-reply\n");
		return;
	}
	char js[4096];
	int k = status_json(h, js + 1, (int)sizeof(js) - 1);
	js[0] = 0x1E;
	send_all(fd, js, (size_t)k + 1);
	out_printf("[serve] reply done in %llu ms%s\n", (unsigned long long)((plat_us() - t0) / 1000),
		r < 0 ? " (model error)" : "");
}

/* a whole request in c->buf: answer it; the caller closes the connection */
static void handle(Conn* c, const ServeHooks* h, char* body, int body_len) {
	char method[8] = "", path[256] = "";
	const char* p = c->buf;
	int i = 0;
	while (*p && *p != ' ' && i + 1 < (int)sizeof(method))
		method[i++] = *p++;
	method[i] = 0;
	while (*p == ' ')
		p++;
	i = 0;
	while (*p && *p != ' ' && *p != '\r' && i + 1 < (int)sizeof(path))
		path[i++] = *p++;
	path[i] = 0;
	char* query = strchr(path, '?');
	if (query)
		*query++ = 0;
	char cid[40] = "";
	Client* cli = NULL;
	if (query && query_get(query, "c", cid, (int)sizeof(cid)))
		cli = client_touch(cid, c->buf);
	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		respond(c->fd, "200 OK", "text/html; charset=utf-8", k_page, sizeof(k_page) - 1);
	} else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
		char js[4096];
		int k = status_json(h, js, (int)sizeof(js));
		respond(c->fd, "200 OK", "application/json", js, (size_t)k);
	} else if (!strcmp(method, "POST") && !strcmp(path, "/api/chat")) {
		body[body_len] = 0;
		/* one line for the model: no NULs, and trimmed */
		for (int i = 0; i < body_len; i++)
			if (!body[i])
				body[i] = ' ';
		if (!body_len) {
			respond(c->fd, "400 Bad Request", "text/plain", "empty message", 13);
			return;
		}
		if (cli)
			cli->msgs++;
		snprintf(g_serve_client, sizeof(g_serve_client), "%.8s", cli ? cli->id : "");
		out_printf("[serve] message (%d bytes)%s%.8s\n", body_len, cli ? " from " : "", cli ? cli->id : "");
		handle_chat(c->fd, h, query, body);
	} else if (!strcmp(method, "POST") && !strcmp(path, "/api/run") && h->set_run) {
		/* where the model runs: reloads it (a new conversation) when the
		 * plan changes; answers with the outcome and the new status */
		char mode[8] = "auto", msg[200], safe[220];
		query_get(query, "m", mode, (int)sizeof(mode));
		out_printf("[serve] run %s requested\n", mode);
		int r = h->set_run(h->ctx, mode, msg, (int)sizeof(msg));
		json_str(safe, (int)sizeof(safe), msg);
		char js[4096];
		int k = snprintf(js, sizeof(js), "{\"ok\":%s,\"msg\":\"%s\",\"status\":", r ? "false" : "true", safe);
		k += status_json(h, js + k, (int)sizeof(js) - k - 2);
		js[k++] = '}';
		respond(c->fd, "200 OK", "application/json", js, (size_t)k);
	} else if (!strcmp(method, "POST") && !strcmp(path, "/api/peer") && h->add_peer) {
		/* a device by address, for networks that drop discovery broadcasts */
		char ip[24] = "", msg[200], safe[220];
		int i = 0;
		for (const char* q = query ? strstr(query, "ip=") : NULL; q && q[3 + i] && q[3 + i] != '&' && i < 23; i++)
			ip[i] = q[3 + i];
		ip[i] = 0;
		int r = h->add_peer(h->ctx, ip, msg, (int)sizeof(msg));
		json_str(safe, (int)sizeof(safe), msg);
		char js[4096];
		int k = snprintf(js, sizeof(js), "{\"ok\":%s,\"msg\":\"%s\",\"status\":", r ? "false" : "true", safe);
		k += status_json(h, js + k, (int)sizeof(js) - k - 2);
		js[k++] = '}';
		respond(c->fd, "200 OK", "application/json", js, (size_t)k);
	} else if (!strcmp(path, "/favicon.ico")) {
		respond(c->fd, "204 No Content", "text/plain", "", 0);
	} else {
		respond(c->fd, "404 Not Found", "text/plain", "not found", 9);
	}
}

/* header length and Content-Length once the headers are in; 0 before */
static int header_end(const char* buf, int have, int* content_len) {
	char* e = strstr(buf, "\r\n\r\n");
	if (!e)
		return 0;
	*content_len = 0;
	for (char* p = (char*)buf; p && p < e; p = strstr(p, "\r\n")) {
		p += 2;
		if (!strncasecmp(p, "Content-Length:", 15))
			*content_len = atoi(p + 15);
	}
	(void)have;
	return (int)(e - buf) + 4;
}

static void drop(Conn* c) {
	plat_tcp_close(c->fd);
	c->fd = -1;
}

int serve_run(int port, const ServeHooks* h) {
	int lfd = plat_tcp_listen(port);
	if (lfd < 0) {
		out_printf("[serve] cannot listen on port %d\n", port);
		return 1;
	}
	for (int i = 0; i < MAX_CONN; i++)
		g_conn[i].fd = -1;
	char ip[32] = "", last_ip[32] = "";
	uint64_t ip_check = 0;
	out_printf("[serve] '%s' listening on port %d\n", h->name, port);
	for (;;) {
		int busy = 0;
		if (h->tick)
			h->tick(h->ctx);
		/* the address can arrive (DHCP) or change at any time: say so */
		if (plat_us() - ip_check > 2000000u) {
			ip_check = plat_us();
			if (plat_ipv4(ip, (int)sizeof(ip)) && strcmp(ip, last_ip)) {
				snprintf(last_ip, sizeof(last_ip), "%s", ip);
				out_printf("[serve] open http://%s:%d/ on a phone on the same network\n", ip, port);
			}
		}
		for (;;) {
			int fd = plat_tcp_accept(lfd);
			if (fd < 0)
				break;
			busy = 1;
			int slot = -1;
			for (int i = 0; i < MAX_CONN && slot < 0; i++)
				if (g_conn[i].fd < 0)
					slot = i;
			if (slot < 0) {   /* full: the oldest idle one makes room */
				slot = 0;
				for (int i = 1; i < MAX_CONN; i++)
					if (g_conn[i].since < g_conn[slot].since)
						slot = i;
				drop(&g_conn[slot]);
			}
			g_conn[slot].fd = fd;
			g_conn[slot].since = plat_us();
			g_conn[slot].have = 0;
		}
		for (int i = 0; i < MAX_CONN; i++) {
			Conn* c = &g_conn[i];
			if (c->fd < 0)
				continue;
			if (c->have < REQ_MAX) {
				long n = plat_tcp_recv(c->fd, c->buf + c->have, (size_t)(REQ_MAX - c->have));
				if (n == 0 || (n < 0 && n != PLAT_AGAIN)) {
					drop(c);
					continue;
				}
				if (n > 0) {
					busy = 1;
					c->have += (int)n;
					c->buf[c->have] = 0;
				}
			}
			int clen = 0, hl = header_end(c->buf, c->have, &clen);
			if (!hl) {
				if (c->have >= REQ_MAX || plat_us() - c->since > (uint64_t)IDLE_MS * 1000u)
					drop(c);
				continue;
			}
			if (clen < 0 || clen > BODY_MAX) {
				respond(c->fd, "413 Payload Too Large", "text/plain", "message too long", 16);
				drop(c);
				continue;
			}
			if (c->have < hl + clen) {
				if (plat_us() - c->since > (uint64_t)IDLE_MS * 1000u)
					drop(c);
				continue;
			}
			handle(c, h, c->buf + hl, clen);
			drop(c);
			busy = 1;
		}
		if (!busy)
			plat_sleep_ms(15);
	}
	return 0;
}
