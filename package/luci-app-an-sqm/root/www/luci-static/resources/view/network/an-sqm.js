'use strict';
'require view';
'require rpc';
'require poll';

/* SPDX-License-Identifier: GPL-2.0-only */
var calls = {};
['config', 'status', 'history', 'flows', 'catalog', 'icons', 'probe', 'apply', 'check', 'reset', 'upload', 'uploadcfg'].forEach(function(name) {
	calls[name] = rpc.declare({
		object: 'luci.an-sqm', method: name, nobatch: true, reject: true,
		params: (name === 'flows' || name === 'catalog' || name === 'icons' || name === 'probe' || name === 'apply' || name === 'check' || name === 'upload' || name === 'uploadcfg') ? ['payload'] : []
	});
});
var methods=['未知','协议','OAF 端口','DNS 推测','OAF 域名','OAF 特征','自定义域名','自定义端口'];
var categories=['其他流量','游戏对战','实时通话','直播互动','影音流媒','社交通讯','网页资讯','办公协作','云盘同步','高速下载','代理隧道','P2P 雷区','系统控制'];
var queueNames = ['控制与实时通话', '游戏与会议', '即时通讯', '直播与网页',
	'常规与未分类', '长视频与缓冲', '云盘与下载', 'P2P 后台'];
var colors = ['#ff666f', '#ff923d', '#f9c34b', '#28c99e', '#27bfd6', '#5d9bff', '#9084ff', '#9dacc3'];
var protocols = ['unknown','tls','http','dns','quic','stun','ssh','bittorrent','sip','http2',
	'mqtt','rtsp','ntp','rdp','dtls','turn','websocket','smb','rtcp','rtp','btdht','bttracker'];
var presets = [
	['智能均衡', '22 20 14 12 12 10 6 4'], ['电竞优先', '22 32 12 10 10 7 5 2'],
	['直播影音', '16 12 10 21 19 14 5 3'], ['八队均分', '1 1 1 1 1 1 1 1']
];
function node(tag, cls, content) {
	var e = document.createElement(tag);
	if (cls) e.className = cls;
	if (content != null) {
		if (Array.isArray(content)) content.forEach(function(n) { if (n != null) e.append(n); });
		else e.textContent = String(content);
	}
	return e;
}
function box(cls, children) { return node('div', cls, children); }
function text(s) { return node('span', '', s); }
function hint(s) { return node('div', 'an-hint', s); }
function title(s) { return node('strong', 'an-title', s); }
function btn(label, action, cls) {
	var b = node('button', 'an-btn ' + (cls || ''), label);
	b.type = 'button'; b.addEventListener('click', action);
	return b;
}
function bytes(n) {
	n=Number(n)||0;
	var i = 0, units = ['B','KiB','MiB','GiB','TiB','PiB'];
	while (n >= 1024 && i < units.length - 1) { n /= 1024; i++; }
	return n.toFixed(i ? 1 : 0) + ' ' + units[i];
}
function count(n) {
	if (typeof n==='string' && /^\d+$/.test(n)) return n.replace(/\B(?=(\d{3})+(?!\d))/g,',');
	return n == null ? '—' : Number(n).toLocaleString('zh-CN');
}
function applicationCell(app) {
	if (!app) return '未关联';
	var d=app.reason, source=methods[app.method]||methods[0];
	var cell=box('an-reason',[node('b','',app.name)]);
	if (!d) { cell.append(hint(source)); return cell; }
	if (d.proto && d.proto!=='unknown') source=String(d.proto).toUpperCase()+' · '+source;
	if (d.origin===1) source+=' · 自定义 #'+d.rule;
	if (d.origin===2) source+=' · oaf.db #'+d.rule;
	cell.append(hint(source));
	if (d.ech) cell.append(hint('ECH 标记 · 未使用外层域名'));
	var group=['','时段策略','固定终端','调度映射'][d.section];
	var cause=group?group+' #'+d.ordinal+' · Q'+d.base+' → Q'+app.q:'原始队列 Q'+d.base;
	cell.append(node('span','an-cause',cause));
	return cell;
}
function choice(values, label) {
	var e=node('select');
	e.setAttribute('aria-label',label);
	values.forEach(function(x) {
		var opt=node('option','',x[1]); opt.value=x[0]; e.append(opt);
	});
	return e;
}
function inputBox(label, input) {
	if (!input.hasAttribute('aria-label')) input.setAttribute('aria-label',label);
	return node('label','an-field',[text(label),input]);
}
function pathKind(d) {
	return d.kind==='ethernet' ? '网口 WAN' : d.kind==='pon' ? (d.bearer==='epon'?'EPON':'PON')+' 光口 WAN' : 'WAN 未确认';
}
function pathText(d) {
	var way=[d.wan];
	if (d.pppoe) way.push('PPPoE');
	if (d.inner!=null) way.push('内层 VLAN '+d.inner);
	if (d.vid!=null) way.push('VLAN '+d.vid);
	if (d.dev!==d.wan) way.push(d.dev);
	if (d.dsa!=null) way.push('DSA '+d.dsa);
	if (d.master && d.master!==d.dev) way.push(d.master);
	way.push('GDM'+d.gdm);
	if (d.channel>=0) {
		if (d.bearer==='gpon') way.push('GEM '+d.gem+' · T-CONT '+d.channel);
		else if (d.bearer==='epon') way.push('LLID 通道 '+d.channel);
		way.push('QDMA'+d.qdma+' / 通道 '+d.channel);
	}
	return way.join('  →  ');
}
function bitrate(n) {
	if (n==null) return '—';
	if (n>=1e9) return (n/1e9).toFixed(2)+' Gbit/s';
	if (n>=1e6) return (n/1e6).toFixed(2)+' Mbit/s';
	return (n/1e3).toFixed(1)+' kbit/s';
}
/* Compare decimal counter strings before converting the difference to
 * a JS Number. Suppress samples spanning a reset or a long poll gap. */
function counterDiff(a,b) {
	function valid(x) {
		return typeof x==='string' && /^(?:0|[1-9]\d{0,19})$/.test(x) &&
			(x.length<20 || x<='18446744073709551615');
	}
	if (!valid(a) || !valid(b)) return null;
	if (typeof BigInt==='function') {
		var n=Number(BigInt(b)-BigInt(a));
		return n>=0 && Number.isSafeInteger(n) ? n : null;
	}
	return Number.isSafeInteger(+a) && Number.isSafeInteger(+b) && +b>=+a ? +b - +a : null;
}
/* Stock QDMA selectors count every packet on a channel. A decrease
 * could be a reset or a 32-bit wrap. Discard that interval either way. */
function channelSample(prev,s) {
	var driver=s.npu||{}, path=s.path||{}, list=rows(s.channels);
	if (!s.running || !path.ready || !path.key || !driver.attached || !s.counter_epoch ||
		!Number.isFinite(driver.uptime) || !list.length) return null;
	var next={at:driver.uptime,key:path.key+'#'+s.counter_epoch,items:[]};
	var dt=prev && next.at-prev.at;
	var stable=prev && prev.key===next.key && dt>=1 && dt<=20;
	list.forEach(function(d){
		var names=rows(d.devices).join(' / ');
		var key=[d.qdma,d.channel,d.role,names].join(':');
		var last=stable && prev.items.find(function(x){return x.key===key;});
		var item={key:key,role:d.role,names:names,qdma:d.qdma,channel:d.channel};
		if ([d.fwd,d.cpu].every(function(n){return Number.isInteger(n) && n>=0 && n<=4294967295;})) {
			item.fwd=d.fwd; item.cpu=d.cpu;
			if (last && d.fwd>=last.fwd && d.cpu>=last.cpu) {
				item.forwarded=Math.round((d.fwd-last.fwd)/dt);
				item.sent=Math.round((d.cpu-last.cpu)/dt);
			}
		}
		next.items.push(item);
	});
	return next;
}
function channelDetails(sample) {
	if (!sample) return hint('暂无可核验的通道计数。');
	return box('an-channels',sample.items.map(function(d){
		var role=d.role==='up'?'上行':d.role==='down'?'下行':'上下行共用';
		var label=box('an-label',[node('b','',role+' · '+d.names),hint('QDMA '+d.qdma+'　通道 '+d.channel)]);
		var data=d.fwd==null?[hint('无通道计数')]:[
			box('an-chip',[text('硬件转发'),node('b','',d.forwarded==null?'待采样':count(d.forwarded)+' 包/秒'),text('读数 '+count(d.fwd))]),
			box('an-chip',[text('CPU 发包'),node('b','',d.sent==null?'待采样':count(d.sent)+' 包/秒'),text('读数 '+count(d.cpu))])];
		return box('an-between',[label,box('an-flex',data)]);
	}));
}
function estimate(history,s,scope) {
	var driver=s.npu||{}, n=scope?(driver.paths||{})[scope]||{}:driver;
	var t=driver.uptime, last=history[history.length-1];
	var current=rows(n.bytes).slice();
	if (!s.running || !s.counter_epoch || !Number.isFinite(t) || current.length!==8) {
		history.length=0; return null;
	}
	if (last && (last.epoch!==s.counter_epoch || last.rewind!==driver.counter_rewind ||
	    t<=last.at || t-last.at>20 ||
	    current.some(function(v,i){return counterDiff(last.values[i],v)==null;}))) history.length=0;
	history.push({at:t,values:current,epoch:s.counter_epoch,rewind:driver.counter_rewind});
	while (history.length>5 || t-history[0].at>40) history.shift();
	var first=history[0], seconds=t-first.at;
	if (seconds<2) return null;
	var diffs=current.map(function(v,i){return counterDiff(first.values[i],v);});
	if (diffs.some(function(x){return x==null;})) return null;
	return {seconds:seconds, values:diffs.map(function(x){return 8*x/seconds;})};
}
/* Lua JSON encoders can serialize an empty array as an empty object. */
function rows(value) { return Array.isArray(value) ? value : []; }
function sum(list) { return rows(list).reduce(function(a,b){return a+Number(b || 0);},0); }
function rate(n) { return n ? (n >= 1000 ? (n / 1000) + ' Mbit/s' : n + ' kbit/s') : '不整形'; }
function dot(q) {
	var e = node('i','an-dot');
	e.style.backgroundColor = colors[q];
	return e;
}
function tag(s, ok) { return node('span', 'an-tag' + (ok ? ' is-ok' : ''), s); }
function metric(k, v, note) {
	return box('an-metric', [hint(k), node('b','',v), hint(note)]);
}
function grid(head, rows) {
	return box('an-table', [node('table','', [
		node('thead','',[node('tr','',head.map(function(x) { return node('th','',x); }))]),
		node('tbody','',rows.map(function(row) {
			return node('tr','',row.map(function(x,i) {
				var cell=node('td','',x instanceof Node ? [x] : x);
				if (typeof head[i]==='string') cell.setAttribute('data-label',head[i]);
				return cell;
			}));
		}))
	])]);
}
/* One explicit lookup per page. Background status polling never reads
 * the catalog, and an old response may not populate the new database. */
/* Optional artwork is read only on demand. Restrict decoding to a single
 * static WebP frame. Bound both the VP8X canvas and the actual frame before
 * passing it to the browser (RFC 9649). No HTML or URLs from the pack. */
function spriteSize(data) {
	var v=new DataView(data.buffer,data.byteOffset,data.byteLength);
	function word(pos) { return v.getUint32(pos,true); }
	function tag(pos) { return String.fromCharCode.apply(null,data.subarray(pos,pos+4)); }
	if (data.length<20 || tag(0)!=='RIFF' || word(4)!==data.length-8 || tag(8)!=='WEBP') return;
	var canvas, frame, i=12;
	while (i<data.length) {
		if (i+8>data.length) return;
		var kind=tag(i), n=word(i+4), p=i+8;
		i=p+n+(n%2);
		if (i>data.length || kind==='ANIM' || kind==='ANMF') return;
		if (kind==='VP8X') {
			if (canvas || p!==20 || n!==10 || (data[p]&2)) return;
			canvas=[1+(word(p+4)&0xffffff),1+(word(p+6)>>>8)];
		}
		else if (kind==='VP8 ') {
			if (frame || n<10 || (data[p]&1) || (word(p+3)&0xffffff)!==0x2a019d) return;
			frame=[v.getUint16(p+6,true)&0x3fff,v.getUint16(p+8,true)&0x3fff];
		}
		else if (kind==='VP8L') {
			if (frame || n<5 || data[p]!==47) return;
			frame=[1+(word(p+1)&0x3fff),1+((word(p+1)>>>14)&0x3fff)];
		}
	}
	if (!frame || frame.some(function(x){return x<1 || x>2048;}) ||
		(canvas && (canvas[0]!==frame[0] || canvas[1]!==frame[1]))) return;
	return frame;
}
function appIcons() {
	var current=null, task=null, generation=0;
	function load(crc,id) {
		var data, sprite;
		function part(off) {
			return calls.icons(JSON.stringify({offset:off,crc32:crc})).then(function(r){
				if (id!==generation) return null;
				checkResponse(r);
				if (r.crc32!==crc || r.offset!==off || !Number.isInteger(r.sprite) || !Number.isInteger(r.grid) ||
					r.sprite<12 || r.sprite>262144 || r.grid<1 || r.grid>262144 ||
					typeof r.chunk!=='string' || r.chunk.length>32768) return null;
				if (!off) { sprite=r.sprite; data=new Uint8Array(sprite+r.grid); }
				if (sprite!==r.sprite || data.length!==r.sprite+r.grid) return null;
				var chunk=atob(r.chunk);
				if (chunk.length!==Math.min(24576,data.length-off)) return null;
				for (var i=0;i<chunk.length;i++) data[off+i]=chunk.charCodeAt(i);
				if (off+i<data.length) return part(off+i);
				var webp=data.subarray(0,sprite), size=spriteSize(webp);
				if (!size) return null;
				var m=JSON.parse(new TextDecoder('utf-8',{fatal:true}).decode(data.subarray(sprite)));
				if (!m || !Number.isInteger(m.cols) || m.cols<1 || m.cols>256 ||
					!m.apps || typeof m.apps!=='object' || Array.isArray(m.apps)) return null;
				var tile=size[0]/m.cols, height=size[1]/tile;
				if (!Number.isInteger(tile) || tile<1 || tile>128 || !Number.isInteger(height) ||
					(m.rows!=null && m.rows!==height) || (m.tile!=null && m.tile!==tile)) return null;
				return createImageBitmap(new Blob([webp],{type:'image/webp'})).then(function(img){
					if (id!==generation || img.width!==size[0] || img.height!==size[1]) { img.close(); return null; }
					return {img:img,tile:tile,apps:m.apps,cols:m.cols,rows:height};
				});
			});
		}
		return part(0).catch(function(){return null;});
	}
	return {
		update:function(db) {
			var next=db && db.version===3 && Number.isInteger(db.crc32)?db.crc32:null;
			if (current===next) return;
			if (task) task.then(function(r){if (r) r.img.close();});
			task=null; generation++; current=next;
		},
		icon:function(app,crc) {
			if (current==null || crc!==current || !Number.isInteger(app) || app<=0 || app>65535 ||
				typeof createImageBitmap!=='function') return null;
			var id=generation, el=node('canvas','an-icon');
			el.width=el.height=18; el.hidden=true; el.setAttribute('aria-hidden','true');
			if (!task) task=load(current,id);
			task.then(function(r){
				if (!r || id!==generation || !Object.prototype.hasOwnProperty.call(r.apps,app)) return;
				var pos=r.apps[app];
				if (!Array.isArray(pos) || pos.length!==2 || !pos.every(Number.isInteger) ||
					pos[0]<0 || pos[1]<0 || pos[0]>=r.cols || pos[1]>=r.rows) return;
				var ctx=el.getContext('2d');
				if (!ctx) return;
				ctx.drawImage(r.img,pos[0]*r.tile,pos[1]*r.tile,r.tile,r.tile,0,0,18,18);
				el.hidden=false;
			});
			return el;
		}
	};
}

function appCatalog(readOnly, draft, icons) {
	var search=node('input'), crc=null, seq=0, pending=false, locked=false;
	var category=choice([['','所有类别']].concat(categories.map(function(v,i){return [i,v];})),'库内类别');
	var queue=choice([['','所有队列']].concat(queueNames.map(function(v,i){return [i,'Q'+i+' · '+v];})),'库内队列');
	var query=btn('检索应用',function(){read(0);},'is-primary');
	var clear=btn('收起结果',function(){reset();});
	var feedback=hint(''), result=box('an-catalog-result'), pages=box('an-flex');
	var toolbar=box('an-flex',[query,clear]);
	var panel=box('an-card an-catalog',[
		box('an-between',[title('库内应用检索'),toolbar]),
		hint('查询已安装的 oaf.db，无需等应用上线。队列按原始规则统计，同一应用可能分到多个队列。'),
		box('an-grid',[inputBox('名称或 ID',search),inputBox('库内类别',category),inputBox('库内队列',queue)]),
		box('an-between',[feedback,pages]),result]);
	search.type='search'; search.maxLength=64; search.placeholder='应用名或 #1201 精确查找';
	feedback.setAttribute('role','status');
	function sync() {
		query.disabled=locked || pending || crc==null;
		pages.querySelectorAll('button').forEach(function(b){b.disabled=locked || pending;});
		result.querySelectorAll('button').forEach(function(b){b.disabled=locked || pending;});
		clear.hidden=!pending && !feedback.textContent;
	}
	function reset() {
		seq++; pending=false;
		feedback.textContent=''; result.replaceChildren(); pages.replaceChildren();
		sync();
	}
	function display(r) {
		var list=rows(r.rows);
		if (r.crc32!==crc || !Number.isInteger(r.total) || !Number.isInteger(r.limit) || r.limit<1 ||
			!Number.isInteger(r.offset) || list.length!==Math.min(r.limit,Math.max(0,r.total-r.offset)))
			throw new Error('应用库已变化或查询结果不完整，请刷新后再试。');
		if (!list.length) { feedback.textContent='没有符合条件的应用。'; return; }
		feedback.textContent='共 '+count(r.total)+' 个应用　'+(r.offset+1)+'–'+(r.offset+list.length);
		if (r.offset>0) pages.append(btn('上一页应用',function(){read(Math.max(r.offset-r.limit,0));}));
		if (r.offset+list.length<r.total) pages.append(btn('下一页应用',function(){read(r.offset+r.limit);}));
		var head=['应用 / ID','类别','域名','七层特征','纯端口','库内队列 · 规则数'];
		if (!readOnly) head.push('操作');
		result.append(grid(head,list.map(function(a) {
			var counts=rows(a.queues), assigned=box('an-flex'), best=0;
			counts.forEach(function(n,i) {
				if (!n) return;
				if (n>counts[best]) best=i;
				assigned.append(box('an-label',[dot(i),text('Q'+i+' · '+count(n))]));
			});
			var cells=[box('',[box('an-appname',[icons.icon(a.id,crc),node('b','',a.name)]),hint('#'+a.id)]),
				rows(a.categories).map(function(i){return categories[i];}).join(' / '),
				count(a.domains),count(a.signatures),count(a.ports),sum(counts)?assigned:'无规则'];
			if (!readOnly) cells.push(sum(counts)?btn('带入调度',function(){
				if (!locked && !pending && r.crc32===crc) draft({id:a.id,name:a.name,q:best});
			},'an-quick'):'—');
			return cells;
		})));
	}
	function read(offset) {
		if (pending || locked || crc==null) return;
		reset();
		var id=seq, data={offset:offset,search:search.value.trim(),crc32:crc};
		if (queue.value!=='') data.queue=Number(queue.value);
		if (category.value!=='') data.category=Number(category.value);
		pending=true; feedback.textContent='正在读取本地规则库…'; sync();
		calls.catalog(JSON.stringify(data)).then(function(r){
			if (id===seq) display(checkResponse(r));
		}).catch(function(e){
			if (id===seq) { reset(); feedback.textContent=e.message || String(e); sync(); }
		}).finally(function(){if (id===seq) { pending=false; sync(); }});
	}
	search.addEventListener('input',reset);
	search.addEventListener('keydown',function(e){
		if (e.key==='Enter' && !e.isComposing) { e.preventDefault(); read(0); }
	});
	category.addEventListener('change',reset);
	queue.addEventListener('change',reset);
	return {
		panel:panel,
		update:function(db) {
			var next=db && Number.isInteger(db.crc32)?db.crc32:null;
			panel.hidden=next==null;
			if (next!==crc) { crc=next; reset(); }
		},
		lock:function(value){locked=value;sync();},
		reset:reset
	};
}
function spark(hours) {
	var max = Math.max.apply(null, hours.concat([1]));
	return box('an-spark',hours.map(function(v,i) {
		var el=node('i');
		el.style.height = (v ? Math.max(8,100*v/max) : 4) + '%';
		el.title = (23-i ? (23-i)+' 小时前' : '本小时') + ' · ' + bytes(v);
		return el;
	}));
}
/* Historical byte samples belong to hardware directions, not individual
 * clients. Read on demand, independently of the five-second status poll.
 */
function hardwareTrend() {
	var names=['光口上行','网口上行','LAN 下行'], keys=['pon','ethernet','down'];
	var picker=choice([['all','全部队列']].concat(queueNames.map(function(name,q){
		return [String(q),'Q'+q+' · '+name];
	})),'硬件趋势队列');
	var content=box('an-duration'), detail=box('an-trend-detail'), state=null, current=23;
	var read=btn('读取硬件趋势',load), close=btn('收起趋势',function(){
		state=null; content.replaceChildren(); close.hidden=true;
	});
	var panel=box('an-card an-trend',[
		box('an-between',[title('近 24 小时硬件队列趋势'),box('an-flex',[read,close])]),
		hint('每分钟采样一次，按路由器的本地时间归入对应小时。仅统计已核验的硬件字节增量，切换出口、计数回退或采样中断时跳过相应间隔。重启后清空。'),content
	]);
	close.hidden=true;
	detail.setAttribute('aria-live','polite');
	picker.addEventListener('change',render);
	function load() {
		read.disabled=true; close.hidden=true; state=null;
		content.replaceChildren(hint('正在读取硬件趋势…'));
		calls.history().then(checkResponse).then(function(data){
			var samples=0;
			if (rows(data.hours).length!==24 || !data.hours.every(function(h){
				if (!h || typeof h.label!=='string') return false;
				if (h.samples==null) return keys.every(function(k){return h[k]==null;});
				if (!Number.isInteger(h.samples) || h.samples<1 || h.samples>3600) return false;
				samples+=h.samples;
				return keys.every(function(k) {
					return rows(h[k]).length===8 && h[k].every(function(v){
						return typeof v==='string' && /^(0|[1-9]\d{0,19})$/.test(v) &&
							(v.length<20 || v<='18446744073709551615');
					});
				});
			}) || samples!==data.samples) throw new Error('硬件历史记录不完整，请重新读取。');
			if (!samples) {
				content.replaceChildren(hint('暂无有效采样。请确认已编入 NPU 流量统计，启用流控并等待至少两次采样。'));
				return;
			}
			state=data; current=23;
			while (!data.hours[current].samples) current--;
			render();
		}).catch(function(e){
			state=null; content.replaceChildren(hint(e.message||'读取硬件趋势失败，请重试。'));
		}).finally(function(){read.disabled=false;close.hidden=false;});
	}
	function render() {
		if (!state) return;
		var data=state.hours.map(function(h){
			if (!h.samples) return {label:h.label,total:0};
			var v=keys.map(function(k){
				return picker.value==='all'?h[k].reduce(function(a,b){return a+Number(b);},0):Number(h[k][+picker.value]);
			});
			return {label:h.label,total:sum(v),values:v,samples:h.samples};
		});
		var max=Math.max.apply(null,data.map(function(h){return h.total;}).concat([1]));
		var chart=box('an-columns'), stamp='上次采样 '+(state.last||'中断')+(state.stale?' · 采样已暂停':'');
		function focus(i) {
			current=i;
			var h=data[i];
			Array.from(chart.children).forEach(function(el,j){
				el.setAttribute('aria-pressed',String(i===j));
			});
			detail.replaceChildren(node('b','',h.label+'　'+(h.values?bytes(h.total):'无有效采样')));
			if (!h.values) return;
			h.values.forEach(function(v,j){
				detail.append(box('an-label',[node('i','an-dot an-bank-'+j),text(names[j]),node('b','',bytes(v))]));
			});
			detail.append(hint(h.samples+' 次采样'));
		}
		data.forEach(function(h,i) {
			var b=btn('',function(){focus(i);},'an-column');
			b.title=h.label+' · '+(h.values?bytes(h.total):'无有效采样');
			b.setAttribute('aria-label',b.title);
			if (!h.values) b.classList.add('is-gap');
			else if (!h.total) b.classList.add('is-zero');
			else h.values.forEach(function(v,j){
				var segment=node('i','an-bank-'+j);
				segment.style.height=100*v/max+'%';
				b.append(segment);
			});
			chart.append(b);
		});
		content.replaceChildren(box('an-between',[picker,hint(stamp+' · '+state.samples+' 次有效采样')]),chart,
			box('an-between',[hint(data[0].label),hint('斜纹为缺测'),hint(data[23].label)]),detail);
		focus(current);
	}
	return panel;
}

function checkResponse(reply) {
	if (!reply || typeof reply !== 'object' || Array.isArray(reply) || reply.error || reply.ok === false)
		throw new Error(reply && reply.error || '无法读取 AN SQM 服务');
	return reply;
}

/* rpcd exec stdin is a pipe. Large single writes can be truncated before
 * the Lua helper sees a complete request. Slice UTF-8 bytes, never JS chars.
 * Each chunk is acknowledged and a failed upload discards the UI token. */
function sendChunks(data, op, progress) {
	var call=op ? calls.uploadcfg : calls.upload;
	function step(offset,token) {
		var end=Math.min(offset+24576,data.length), last=end===data.length;
		var chunk=btoa(String.fromCharCode.apply(null,data.subarray(offset,end)));
		var payload={offset:offset,token:token,chunk:chunk,last:last};
		if (op) payload.op=op;
		return call(JSON.stringify(payload)).then(checkResponse).then(function(r){
			if (r.ok!==true || r.offset!==end || (!last && (!r.token || typeof r.token!=='string')))
				throw new Error('上传进度未确认，请检查连接后重新上传。');
			progress(Math.floor(end*100/data.length));
			if (!last) return step(end,r.token);
			return op ? checkResponse(r.result) : r;
		});
	}
	return step(0,'');
}
function checkedStatus(r) {
	checkResponse(r);
	if (typeof r.running!=='boolean') throw new Error('服务状态数据不完整');
	return r;
}
function checkWrite(r) {
	checkResponse(r);
	if (r.ok!==true) throw new Error('操作未得到确认，请重新载入后核对。');
	return r;
}
/* Only fresh status replies advance the baseline. Changing tabs, showing
 * diagnostics and switching meters can redraw the same sample many times. */
function snapshot(s) {
	if (!s.running || !s.counter_epoch) return null;
	var nf=s.nfq || {}, l=s.l7 || {};
	function listener(q) {
		if (nf.available && q && q.bound)
			return {id:q.id, dropped:q.dropped, user:q.user_dropped};
	}
	return {at:Date.now(), epoch:s.counter_epoch, bypass:s.bypass, fallback:s.parse_fallback,
		hw:(s.npu||{}).hw_error, token:l.token, lost:l.lost, gone:l.verdict_gone,
		queue:l.queue_id, reset:l.reset_id, rewind:(s.npu||{}).counter_rewind,
		partial:(s.npu||{}).hw_partial,unmapped:(s.npu||{}).pon_unmapped,
		main:listener(nf.main), dns:nf.dns_enabled && listener(nf.dns)};
}
function compareSamples(old, now) {
	// Do not attribute historic events to a new poll after a restart, a
	// counter reset, a failed request or more than two missed refreshes.
	if (!old || !now || old.epoch!==now.epoch || now.at<old.at || now.at-old.at>20000) return null;
	function delta(a,b) {
		return Number.isSafeInteger(a) && Number.isSafeInteger(b) && b>=a && a>=0 ? b-a : null;
	}
	function drops(a,b) {
		return !!(a && b && a.id!=null && a.id===b.id &&
			(delta(a.dropped,b.dropped) || delta(a.user,b.user)));
	}
	var same=now.token && now.token===old.token && now.queue!=null &&
		now.queue===old.queue && now.reset===old.reset;
	return {bypass:delta(old.bypass,now.bypass), fallback:delta(old.fallback,now.fallback),
		hw:delta(old.hw,now.hw), partial:delta(old.partial,now.partial),
		unmapped:delta(old.unmapped,now.unmapped), rewind:delta(old.rewind,now.rewind),
		lost:same && delta(old.lost,now.lost), gone:same && delta(old.gone,now.gone),
		main:drops(old.main,now.main), dns:drops(old.dns,now.dns)};
}
/* A QDMA channel can carry many applications. Only compare the same
 * paired and attributed FOE slots, with independent hardware deltas. */
function verifyPairs(a,b) {
	if (!a.available || !b.available || !a.epoch || b.epoch!==a.epoch || b.kind!==a.kind ||
	    !Number.isFinite(b.at-a.at) || b.at-a.at<4.9 || b.at-a.at>30)
		throw new Error('接入方式、策略、计数模式或采样时间已改变，请重新核验。');
	if (!a.warnings || a.warnings!==b.warnings)
		throw new Error('采样期间硬件异常计数发生变化，请查看诊断，减少其他流量后重试。');
	function index(list) {
		var found=new Map();
		rows(list).forEach(function(row) {
			if (!row.key || found.has(row.key)) throw new Error('槽位记录异常，请重新核验。');
			found.set(row.key,row);
		});
		return found;
	}
	var first=index(a.rows), confirmed=[], stable=0;
	index(b.rows).forEach(function(y,key){
		var x=first.get(key);
		if (!x || x.q!==y.q || x.id!==y.id || x.name!==y.name || x.method!==y.method) return;
		stable++;
		var up=counterDiff(x.up,y.up), down=counterDiff(x.down,y.down),
			tx=counterDiff(x.tx,y.tx), rx=counterDiff(x.rx,y.rx);
		if (tx>0 && rx>0 && up>=tx && down>=rx)
			confirmed.push({row:y,up:up,down:down,tx:tx,rx:rx});
	});
	return {stable:stable,list:confirmed.sort(function(a,b){return (b.up+b.down)-(a.up+a.down);})};
}
function verifyPanel() {
	var client=node('input'), output=box('an-verified'), serial=0;
	client.maxLength=39; client.placeholder='可选，留空检查全部终端';
	var button=btn('核验双向转发',start,'is-primary');
	function clear() {
		serial++;
		button.disabled=false;
		output.replaceChildren();
	}
	client.addEventListener('input',clear);
	function summary(s) {
		return pathKind(s)+' · 成对 '+s.paired+' · 缺少硬件计数 '+s.uncounted+' · 未关联分类 '+s.unlinked+
			(s.limited?' · 样本已截断，建议按终端核验':'');
	}
	function start() {
		var id=++serial, filter={verify:true}, address=client.value.trim();
		if (address) filter.client=address;
		button.disabled=true;
		output.replaceChildren(hint('正在读取硬件计数…'));
		function read() { return calls.flows(JSON.stringify(filter)).then(checkResponse); }
		read().then(function(a) {
			if (id!==serial) return;
			if (!a.available) throw new Error('未开启或无法读取逐流硬件统计。需在内核中启用 NET_AIROHA_FLOW_STATS 才能核验实际转发。');
			if (!rows(a.rows).length) {
				output.replaceChildren(hint(summary(a)),hint('暂无可核验的连接，请保持有线终端的新连接双向传输后重试。'));
				return;
			}
			output.replaceChildren(hint(summary(a)),hint('已读取 '+a.rows.length+' 对绑定。5 秒后复核，请保持双向传输。'));
			return new Promise(function(resolve){setTimeout(resolve,5000);}).then(function(){
				if (id!==serial || !output.isConnected) return;
				return read().then(function(b) {
					if (id!==serial) return;
					var result=verifyPairs(a,b), ok=result.list.length;
					output.replaceChildren(hint(summary(b)+' · 间隔 '+(b.at-a.at).toFixed(1)+' 秒 · '+new Date().toLocaleTimeString()),
						tag('稳定连接 '+result.stable+' · 双向增长 '+ok,ok>0));
					if (!ok) {
						output.append(hint('未观察到同一连接双向包数与字节数同时增长。请检查硬件统计并保持连接活跃。'));
						return;
					}
					output.append(grid(['应用 · 来源','逻辑队列 / QID','上行新增','下行新增'],result.list.map(function(h){
						var row=h.row;
						return [box('an-reason',[node('b','',row.name),hint(methods[row.method]||methods[0])]),
							'Q'+row.q+' / '+(7-row.q),bytes(h.up)+' · '+count(h.tx)+' 包',bytes(h.down)+' · '+count(h.rx)+' 包'];
					})));
				});
			});
		}).catch(function(e){if (id===serial) output.replaceChildren(hint(e.message));})
		  .finally(function(){if (id===serial) button.disabled=false;});
	}
	return {clear:clear,panel:box('an-verify',[
		box('an-between',[title('同一连接双向核验'),button]),
		hint('独立于上方筛选。两次读取相同槽位、代次和队列，仅列出上下行硬件包数与字节数均增长的连接。每次最多核验 64 对。'),
		inputBox('核验终端 IP',client),output])};
}
return view.extend({
	handleSaveApply: null, handleSave: null, handleReset: null,
	load: function() {
		return Promise.all([calls.config(),calls.status().then(checkedStatus).catch(function(e){
			return {running:false,unavailable:true,problem:'暂时无法读取服务状态，稍后自动重试。'+e.message};
		})]);
	},
	render: function(data) {
		var config=checkResponse(data[0]).config, status=data[1];
		if (!config || !Number.isInteger(config.revision)) throw new Error('未能读取完整配置，请重新载入。');
		var readOnly=typeof L.hasViewPermission==='function' && L.hasViewPermission()===false;
		config.uplink=config.uplink||'auto';
		var samples=[], scope='', observed=estimate(samples,status), probeId=0;
		var channelView=channelSample(null,status);
		var busy=false, requestId=0, flowId=0, resetButton, baseline=snapshot(status), recent=null;
		var root=box('an-sqm'), css=node('link');
		css.rel='stylesheet'; css.href=L.resource('an-sqm/style.css');
		var live=box('an-flex'), info=box('an-info'), warning=box('an-alert'), flash=box('an-alert');
		var notice=box('an-notice');
		notice.setAttribute('role','status');
		warning.setAttribute('role','alert');
		var overview=box(''), devices=box('an-card'), flows=box('an-card'), paused=false, loading=false, showStats=false, meter='binds';
		var fields={}, tabs=[], panels=[], message=box('an-feedback'), switches=box('an-tabs');
		var pause=btn('暂停刷新', function() {
			paused=!paused; pause.textContent=paused?'继续刷新':'暂停刷新';
			baseline=recent=null; samples.length=0; observed=null; channelView=null;
			if (!busy) { requestId++; loading=false; }
			draw(status);
			if (!paused) refresh();
		});
		function receive(s) {
			var next=paused || document.hidden ? null : snapshot(s);
			recent=compareSamples(baseline,next);
			observed=estimate(samples,next ? s : {},scope);
			channelView=paused || document.hidden ? null : channelSample(channelView,s);
			baseline=next;
			if ((status.path||{}).key!==(s.path||{}).key || (status.running && !s.running) ||
				(status.l7||{}).token!==(s.l7||{}).token || status.counter_epoch!==s.counter_epoch || !!(status.npu||{}).attached!==!!(s.npu||{}).attached) {
				forgetTerminals();
				flowId++; readButton.disabled=false;
				flowData.replaceChildren(hint('出口状态已改变，请重新读取快照。'));
				invalidateProbe();
			}
			status=s;
			draw(s);
		}
		function problem(err) {
			flash.hidden=false; flash.textContent=String(err.message || err);
			message.textContent=flash.textContent;
			message.classList.add('bad');
		}
		function success(s) {
			flash.hidden=true; message.textContent=s; message.classList.remove('bad');
		}
		function field(key, label, kind, opts) {
			var input=node(kind==='select'?'select':kind==='textblock'?'textarea':'input');
			if (kind==='select') opts.forEach(function(o){
				var opt=node('option','',o[1]); opt.value=o[0]; input.append(opt);
			});
			else if (kind==='textblock') { input.rows=opts; input.spellcheck=false; }
			else input.type=kind || 'text';
			if (kind==='checkbox') input.checked=!!config[key];
			else input.value=config[key]==null?'':config[key];
			if (kind==='number') { input.min=0; input.max=key.indexOf('channel')===0 ? 3 : 10000000; }
			input.name=key;
			fields[key]=input;
			return node('label',kind==='checkbox'?'an-line':'an-field',[text(label),input]);
		}
		function select(i) {
			if (panels[i].hidden && !message.classList.contains('bad')) message.textContent='';
			panels.forEach(function(p,j) {
				p.hidden=i!==j;
				tabs[j].setAttribute('aria-selected',i===j?'true':'false');
			});
		}
		function tab(name, detail, panel) {
			var i=panels.length;
			var b=btn('',function(){ select(i); },'an-tab');
			b.setAttribute('role','tab');
			b.append(node('b','',(i+1)+' · '+name),hint(detail));
			switches.append(b); tabs.push(b); panels.push(panel);
		}
		var hostBox=box('an-card',[title('终端固定队列'), hint('每行填写地址、队列和设备名。可用单播 MAC、IP 或对齐的 CIDR 网段。同一 MAC 可覆盖 IPv4 和 IPv6。'),
			field('hosts','终端 MAC 或 IP　Q0–Q7　设备名','textblock',4),
			hint('示例　02:00:00:75:81:aa  Q5  客厅电视'),
			hint('MAC 规则需内核提供 LAN 侧源地址。下级路由器后的终端可能共用一个 MAC。地址随机化、换网卡或缺失时，使用 IP 或网段规则。')]);
		var timeBox=box('an-card',[title('时段管控策略'),hint('使用路由器本地时间，支持 MAC、IP、网段或 *。可选 days=12345 表示周一至周五。跨午夜按开始日计算。时段优先于固定队列，策略针对新连接。'),
			field('times','终端地址或 *　开始时间　结束时间　Q0–Q7','textblock',4),
			hint('示例　192.168.1.0/24  22:30  07:00  Q7  days=12345')]);
		var dbInfo=box('an-hint'), dbQueues=box('an-db-queues'), uploadInfo=box('an-hint');
		uploadInfo.setAttribute('role','status');
		var database=node('input'); database.type='file'; database.accept='.db';
		database.setAttribute('aria-label','选择 oaf.db');
		var uploadButton=btn('上传并校验',upload,'is-primary');
		uploadButton.disabled=true;
		database.addEventListener('change',function(){
			uploadButton.disabled=busy || readOnly || !database.files.length;
			uploadInfo.textContent='';
		});
		function lock(value) {
			busy=value;
			catalog.lock(value);
			if (value) { requestId++; loading=false; invalidateProbe(); }
			detect.disabled=busy || probeBusy;
			var disabled=readOnly || busy;
			checkBtn.disabled=saveBtn.disabled=file.disabled=database.disabled=disabled;
			uploadButton.disabled=disabled || !database.files.length;
			Object.keys(fields).forEach(function(k){ fields[k].disabled=disabled; });
			syncChannels();
			options.querySelectorAll('button').forEach(function(b){ b.disabled=disabled; });
			draftPanel.querySelectorAll('button,input,select').forEach(function(e){e.disabled=disabled;});
			[matchCategory,matchValue,matchProtocol].forEach(function(e){e.disabled=disabled;});
			root.querySelectorAll('.an-quick').forEach(function(e){e.disabled=disabled;});
			if (resetButton) resetButton.disabled=disabled || !status.running;
		}
		function upload() {
			var f=database.files[0];
			if (!f || busy || readOnly) return;
			if (f.size<28 || f.size>524316) {
				uploadInfo.textContent='文件大小超出 ZOAF 格式范围。'; return;
			}
			lock(true);
			uploadInfo.textContent='正在检查文件…';
			f.arrayBuffer().then(function(buffer){
				var a=new Uint8Array(buffer), v=new DataView(buffer);
				var version=v.getUint16(4,true);
				if (v.getUint32(0,false)!==0x5a4f4146 || (version!==2 && version!==3) ||
					v.getUint16(6,true) || v.getUint32(16,true)>16384 || v.getUint32(20,true)!==a.length-28)
					throw new Error('请选择有效的 ZOAF v2 或 v3 数据库。');
				var crc=-1;
				for (var i=28;i<a.length;i++) {
					crc^=a[i];
					for (var bit=0;bit<8;bit++) crc=(crc>>>1)^((crc&1)?0xedb88320:0);
				}
				if ((~crc>>>0)!==v.getUint32(24,true))
					throw new Error('CRC32 校验失败，请重新导出数据库。');
				return sendChunks(a,null,function(p){
					uploadInfo.textContent='正在上传 '+p+'%';
				}).then(function(r) {
					database.value='';
					catalog.reset();
					var summary=r.db ? '，'+count(r.db.apps)+' 个应用、'+count(r.db.rules)+' 条规则' : '';
					uploadInfo.textContent='数据库已校验'+summary+'。已启用数据库的服务会热重载，新连接生效。其他情况请勾选「启用 oaf.db」后保存并应用。';
					if (r.db && r.db.archived)
						uploadInfo.textContent+=' 两份损坏的旧文件保存在 /etc/an-sqm/oaf.db.an-sqm-damaged-*。';
					return refresh(true);
				});
			}).catch(function(e){
				uploadInfo.textContent=e.message || String(e);
			}).finally(function(){lock(false);});
		}
		var dbBox=box('an-card',[box('an-between',[title('应用特征库'),field('db','启用 oaf.db','checkbox')]),
			dbInfo,dbQueues,hint('支持自编译的 ZOAF v2 / v3，含域名、端口、HTTP URI 与字节特征。上传会替换路由器上的数据库，请保留原文件。'),
			box('an-flex',[database,uploadButton]), uploadInfo,
			field('dns','启用终端独立的 UDP DNS 线索','checkbox'),
			hint('同一终端近期查询过的地址可用于辅助分类。共享 CDN 可能误分，加密 DNS 无法提供此类线索。')]);
		var art=appIcons(), catalog=appCatalog(readOnly,draftFrom,art);
		var mapBox=box('an-card',[title('应用与协议调度'),
			hint('时段策略 → 固定终端 → 调度映射 → 自定义域名 → OAF 七层规则 → DNS 线索 → 自定义端口 → OAF 端口 → 协议 → Q4。映射按首条匹配生效，可在行尾加起止时间。'),
			field('maps','类型　匹配值　Q0–Q7　[开始时间　结束时间]','textblock',5),
			hint('示例　app 1201 Q1　｜　category 4 Q2 19:00 23:00　｜　proto tls Q4　｜　alpn h2 Q3'),
			hint('proto 可选 '+protocols.join('、')+'。bittorrent 也匹配 btdht 和 bttracker。ALPN 使用握手中可见的首选协议。'),
			hint(categories.slice(1).map(function(c,i){ return (i+1)+' '+c; }).join('　'))]);
		var draftPanel=box('an-compose'), mappingStats=box('an-matches'), timeStats=box('an-matches'), hostStats=box('an-matches');
		var matchKind=choice([['app','应用 ID'],['category','应用类别'],['proto','协议'],['alpn','ALPN']],'匹配类型');
		var matchValue=node('input'), matchProtocol=choice(protocols.map(function(k){return [k,k==='unknown'?'未识别':k.toUpperCase()];}),'匹配协议');
		var matchCategory=choice(categories.map(function(k,i){return [i,k];}),'匹配类别');
		var matchQueue=choice(queueNames.map(function(k,i){return [i,'Q'+i+' · '+k];}),'目标队列');
		var proof=choice([['','全部来源'],['direct','直接识别'],['dns','仅 DNS 推测'],['port','仅端口匹配']],'判定来源');
		var source=node('input'), start=node('input'), end=node('input'), days=box('an-flex an-days');
		var composerHint=hint(''), composerPreview=node('code','an-preview'), messageDraft=hint('');
		var dayFields=[], valueBox=box('');
		matchQueue.value='1'; matchProtocol.value='rtp';
		source.placeholder='留空为全部，或填 MAC / IP / CIDR'; start.type=end.type='time';
		['一','二','三','四','五','六','日'].forEach(function(day,i){
			var e=node('input'); e.type='checkbox'; e.checked=true;
			e.setAttribute('aria-label','星期'+day); dayFields.push(e);
			days.append(node('label','an-day',[e,text('周'+day)]));
		});
		function makeMapping() {
			var k=matchKind.value, v=k==='category'?matchCategory.value:k==='proto'?matchProtocol.value:matchValue.value.trim();
			var src=source.value.trim(), mask='';
			if (k==='app' && (!/^\d+$/.test(v) || +v<1 || +v>65535)) throw new Error('请填写 1–65535 的应用 ID');
			if (k==='alpn' && !/^[a-zA-Z0-9_.+\/-]{1,63}$/.test(v)) throw new Error('请填写有效的 ALPN 名称');
			if (src && !/^[0-9A-Fa-f.:]+(?:\/[0-9]{1,3})?$/.test(src)) throw new Error('请填写终端 MAC、IP 或网络地址');
			if (!!start.value!==!!end.value || (start.value && start.value===end.value))
				throw new Error('起止时间需同时填写且不同，全天请同时留空');
			dayFields.forEach(function(el,i){ if (el.checked) mask+=String(i+1); });
			if (!mask) throw new Error('至少选择一天');
			var line=k+' '+v+' Q'+matchQueue.value;
			if (start.value) line+=' '+start.value+' '+end.value;
			if (src) line+=' src='+src;
			if (mask.length<7) line+=' days='+mask;
			if (proof.value) line+=' evidence='+proof.value;
			return line;
		}
		function previewRule() {
			messageDraft.textContent='';
			try { composerPreview.textContent=makeMapping(); composerPreview.classList.remove('bad'); }
			catch (e) { composerPreview.textContent=e.message; composerPreview.classList.add('bad'); }
		}
		function changeType() {
			var k=matchKind.value;
			matchValue.setAttribute('aria-label',k==='alpn'?'协议名称':'应用 ID');
			matchValue.placeholder=k==='alpn'?'例如 h2':'例如 1201';
			valueBox.replaceChildren(k==='proto'?inputBox('协议',matchProtocol):
				k==='category'?inputBox('类别',matchCategory):inputBox(k==='alpn'?'协议名称':'应用 ID',matchValue));
			composerHint.textContent=k==='app'?'可从上方库内检索或总览排行带入 ID。':k==='proto'?'仅匹配解析器识别到的协议，RTP 至少要有同方向三个连续序号，且时间戳有变化。':
				k==='alpn'?'只匹配握手中可见的 ALPN。':'类别编号沿用当前 oaf.db。';
			previewRule();
		}
		function linesOf(s) {
			return s.split(/\r?\n/).map(function(x){return x.trim();}).filter(function(x){return x && x[0]!=='#';});
		}
		var addRule=btn('加入调度草稿',function(){
			if (readOnly || busy) return;
			try {
				var line=makeMapping(), list=linesOf(fields.maps.value);
				if (list.indexOf(line)!==-1) throw new Error('草稿中已存在相同的映射');
				if (list.length>=256) throw new Error('最多添加 256 条调度映射');
				var old=fields.maps.value;
				fields.maps.value=old+(old && !old.endsWith('\n')?'\n':'')+line+'\n';
				messageDraft.textContent='已加入第 '+(list.length+1)+' 条，请检查后保存并应用。';
				messageDraft.classList.remove('bad');
				drawMatches(status);
			}
			catch (e) { messageDraft.textContent=e.message; messageDraft.classList.add('bad'); }
		},'is-primary');
		draftPanel.append(box('an-between',[node('b','','组合调度条件'),composerHint]),
			box('an-grid',[inputBox('匹配类型',matchKind),valueBox,inputBox('目标队列',matchQueue),inputBox('判定来源',proof)]),
			box('an-grid',[inputBox('终端范围',source),inputBox('开始时间',start),inputBox('结束时间',end)]),
			days,hint('按本地时间执行。跨午夜从开始日计算，保留全部星期表示每天。直接识别包括协议结构、域名和报文特征。'),
			box('an-between',[composerPreview,addRule]),messageDraft);
		matchKind.addEventListener('change',function(){matchValue.value='';changeType();});
		draftPanel.addEventListener('input',previewRule);
		draftPanel.addEventListener('change',previewRule);
		changeType();
		mapBox.insertBefore(draftPanel,fields.maps.parentElement);
		mapBox.append(mappingStats); hostBox.append(hostStats); timeBox.append(timeStats);
		function draftFrom(a,ip) {
			if (busy || readOnly || !a.id) return;
			matchKind.value='app'; matchValue.value=String(a.id); matchQueue.value=String(a.q);
			source.value=ip||''; proof.value=''; start.value=end.value='';
			dayFields.forEach(function(el){el.checked=true;});
			changeType(); select(3); matchQueue.focus();
			messageDraft.textContent='已带入 '+a.name+'，请选择目标队列和生效条件。';
			draftPanel.scrollIntoView({block:'center'});
		}
		function drawMatches(s) {
			var counts=rows((s.l7||{}).map_hits), rule=s.policy||{}, offset=0;
			var stable=s.running && rule.revision===config.revision &&
				counts.length===rule.times+rule.hosts+rule.maps;
			[['times',timeStats],['hosts',hostStats],['maps',mappingStats]].forEach(function(pair){
				var key=pair[0], container=pair[1], list=linesOf(fields[key].value);
				container.replaceChildren();
				if (list.length && stable && list.length===rule[key] && fields[key].value===config[key]) {
					var summary=box('an-apps');
					list.forEach(function(line,i){
						var el=box('an-chip',[text('#'+(i+1)),node('b','',count(counts[offset+i])+' 次')]);
						el.title=line; summary.append(el);
					});
					container.append(hint('当前策略命中次数，编号按有效规则顺序排列，跳过空行和注释。'),summary);
				}
				else if (list.length) container.append(hint('草稿与运行策略一致后显示命中统计。'));
				offset+=rule[key]||0;
			});
		}
		['times','hosts','maps'].forEach(function(k){
			fields[k].addEventListener('input',function(){drawMatches(status);});
		});
		var rulesBox=box('an-card',[title('自定义域名与端口'),
			hint('域名按标签边界匹配后缀，协议可选 any、tcp、udp。端口和域名可用 - 省略其中一项。'),
			field('rules','队列　协议　服务端端口　域名后缀　名称','textblock',9),
			hint('示例　Q1 udp 10000-10100,12000 - 游戏　｜　Q5 tcp 443 media.example.org 家庭影院')]);
		var file=node('input'); file.type='file'; file.accept='.txt,.rules';
		file.setAttribute('aria-label','导入文本规则');
		file.addEventListener('change',function() {
			var f=file.files[0]; if (!f || busy || readOnly) return;
			if (f.size>196608) return problem(new Error('规则文件超过 192 KiB'));
			lock(true);
			f.text().then(function(s){
				if (s.includes('\0') || s.includes('\uFFFD')) throw new Error('请使用 UTF-8 文本，oaf.db 请在「应用特征库」中上传。');
				fields.rules.value=s;
				success('已载入草稿，检查通过后再保存。');
			}).catch(problem).finally(function(){file.value='';lock(false);});
		});
		rulesBox.append(box('an-flex',[text('导入文本到草稿'),file]));
		var flowDir=choice([['','全部方向'],['up','上行'],['down','下行']],'流量方向');
		var flowQ=choice([['','全部队列']].concat(queueNames.map(function(k,i){return [String(i),'Q'+i+' · '+k];})),'逻辑队列');
		var flowSearch=node('input'), flowData=box(''), lastFilter='', exactClient='', exactApp=null;
		flowSearch.placeholder='IP、端口或地址片段'; flowSearch.maxLength=128;
		function readFlows(offset) {
			var filter={search:flowSearch.value.trim(),annotate:true};
			if (exactApp && flowSearch.value===exactApp.name) { filter.app=exactApp; filter.search=''; }
			if (exactClient && exactClient===filter.search) { filter.client=exactClient; filter.search=''; }
			if (flowDir.value) filter.dir=flowDir.value;
			if (flowQ.value!=='') filter.queue=+flowQ.value;
			var name=JSON.stringify(filter), id=++flowId;
			filter.offset=name===lastFilter?(offset||0):0;
			lastFilter=name;
			readButton.disabled=true;
			flowData.replaceChildren(hint('正在核验硬件绑定…'));
			calls.flows(JSON.stringify(filter)).then(checkResponse).then(function(r){
				if (id!==flowId) return;
				if (!Number.isInteger(r.bound)) throw new Error('硬件流表快照不完整，请重试。');
				var counts=rows(r.qids).slice().reverse().map(function(n,i){ return tag('Q'+i+' · '+n,n>0); });
				var ppe=r.npu||{}, entries=rows(r.rows), limit=r.limit||64, start=r.offset||0;
				var matched=r.matched==null?r.bound:r.matched;
				var capacity=ppe.physical_slots?'已开启硬件流量统计，部分 SRAM 用于计数。':'';
				var prev=btn('上一页',function(){readFlows(Math.max(0,start-limit));});
				var next=btn('下一页',function(){readFlows(start+limit);});
				prev.disabled=start===0; next.disabled=start+limit>=matched;
				flowData.replaceChildren(
					hint('快照时间 '+new Date().toLocaleTimeString('zh-CN')+' · 已核验 '+count(r.bound)+' / '+count(ppe.capacity)+' 条。'+capacity),
					box('an-flex',[tag('光口上行 '+count(r.pon),r.pon>0),tag('网口上行 '+count(r.eth),r.eth>0),
						tag('LAN 下行 '+count(r.down),r.down>0),tag('可计数 '+count(r.counted),r.counted>0)]),
					box('an-flex',counts));
				if (r.annotation_error) flowData.append(hint('应用关联暂不可用 · '+r.annotation_error));
				if (filter.app) flowData.append(hint('精确应用 '+filter.app.name+' · '+(methods[filter.app.method]||methods[0])+' · Q'+filter.app.q+'，编辑筛选地址可取消。'));
				if (entries.length) {
					flowData.append(grid(['槽位 / 代次','方向 · 出口','原始流','应用 · 判定依据','通道','队列 / QID','DSCP','包数','硬件字节'],entries.map(function(v){
						var volume=node('span','',v.bytes==null?'无计数':bytes(v.bytes));
						if (v.bytes!=null) volume.title=count(v.bytes)+' B';
						var route=(v.dir==='up'?'↑ 上行':'↓ 下行')+' · '+(v.path==='pon'?'PON':'网口')+' #'+v.ifindex;
						return [v.id+' / '+v.generation,route,box('an-tuple',[node('b','',String(v.proto||'').toUpperCase()),text(v.tuple||'—'),v.client?hint('终端 '+v.client):null]),
							applicationCell(v.app),
							v.channel,'Q'+v.queue+' / '+v.qid,v.dscp,count(v.packets),volume];
					})));
				}
				else flowData.append(hint('没有匹配的硬件绑定。请用新的有线连接验证，或调整筛选条件。'));
				flowData.append(box('an-between an-pages',[hint((filter.client?'精确终端 '+filter.client+' · ':'')+'筛选结果 '+count(matched)+' 条'+
					(entries.length?' · 第 '+(start+1)+'–'+(start+entries.length)+' 条':'')),box('an-flex',[prev,next])]));
			}).catch(function(e){if (id===flowId) flowData.replaceChildren(hint(e.message));})
			  .finally(function(){if (id===flowId) readButton.disabled=false;});
		}
		var readButton=btn('读取硬件流表',function(){readFlows(0);},'is-primary');
		flowSearch.addEventListener('keydown',function(e){
			if (e.key==='Enter' && !readButton.disabled) { e.preventDefault(); readFlows(0); }
		});
		[flowSearch,flowDir,flowQ].forEach(function(el){
			el.addEventListener('input',function(){
				if (el===flowSearch) { exactClient=''; exactApp=null; }
				flowId++; readButton.disabled=false;
				flowData.replaceChildren(hint('筛选条件已变更，请重新读取快照。'));
			});
		});
		var verification=verifyPanel();
		flows.append(box('an-between',[title('PPE 绑定快照'),readButton]),
			hint('仅列出已核验归属的 AN 智能 SQM 硬件流。出口显示物理设备索引。Q0–Q7 对应 QID 7–0。翻页时重新读取硬件。# 按各组有效规则从 1 编号，忽略注释和空行。箭头表示调度策略命中前后的队列。'),
			box('an-grid',[inputBox('流量方向',flowDir),inputBox('逻辑队列',flowQ),inputBox('筛选地址',flowSearch)]),flowData,verification.panel);
		function forgetTerminals() {
			verification.clear();
			hardwareClients.clear();
			hardwareApps.clear();
		}
		function openGroup(h) {
			flowDir.value=flowQ.value='';
			exactClient=h.ip||'';
			exactApp=h.app||null;
			flowSearch.value=exactApp?exactApp.name:exactClient;
			select(4);
			readFlows(0);
		}
		function volumeCell(label,measured,value) {
			var item=box('an-device-metric',[hint(label),node('b','',measured?bytes(value):'无计数')]);
			if (measured) item.title=count(value)+' B';
			return item;
		}
		function hardwareSummary(apps) {
			var serial=0, data=box('an-device-data'), titleText=apps?'应用':'终端';
			function clear() {
				serial++;
				read.disabled=false;
				fold.hidden=true;
				data.replaceChildren();
			}
			function list() {
				var id=++serial;
				read.disabled=true; fold.hidden=false;
				data.replaceChildren(hint('正在核验'+titleText+'绑定…'));
				calls.flows(JSON.stringify(apps?{applications:true}:{clients:true})).then(checkResponse).then(function(r) {
					if (id!==serial) return;
					if (!Number.isInteger(apps?r.groups:r.addresses) || !Number.isInteger(r.bound))
						throw new Error(titleText+'快照不完整，请更新后端或重试。');
					var entries=rows(r.rows);
					data.replaceChildren(box('an-flex',[
						hint('快照时间 '+new Date().toLocaleTimeString('zh-CN')),
						tag('已核验 '+count(r.bound)+' 条',r.bound>0),
						tag('可计数 '+count(r.counted)+' 条',r.counted>0),
						hint('展示 '+entries.length+(apps?' 个分组':' 个地址'))]));
					if (r.unattributed || r.omitted)
						data.append(hint('未关联'+titleText+' '+count(r.unattributed)+' 条 · 超出汇总范围 '+count(r.omitted)+' 条。'));
					if (!r.hit_capable) data.append(hint('硬件流量计数不可用，本次仅显示核验绑定。'));
					if (!entries.length) data.append(hint(apps?'没有可关联的绑定，请建立新连接后重试。':'没有可归属到内网地址的硬件绑定。'));
					entries.forEach(function(h){
						var detail=btn('查看流表',function(){openGroup(h);});
						var a=h.app, name=apps?a.name:h.ip;
						detail.setAttribute('aria-label','查看 '+name+' 的流表');
						var first=apps?box('',[box('an-flex',[dot(a.q),node('b','',name),text('Q'+a.q)]),
							hint((methods[a.method]||methods[0])+(a.id?' · ID '+a.id:''))]):
							box('',[node('b','',h.ip),hint('光口上行 '+count(h.pon)+' · 网口上行 '+count(h.ethernet))]);
						data.append(box('an-device-row',[
							first,box('an-device-metric',[hint('可计数 / 绑定'),node('b','',count(h.counted)+' / '+count(h.bound))]),
							volumeCell('↑  NPU 上行',h.up_counted,h.up),volumeCell('↓  NPU 下行',h.down_counted,h.down),
							box('an-device-metric',[hint('NPU 包数'),node('b','',h.counted?count(h.packets):'无计数')]),detail]));
					});
				}).catch(function(e){if (id===serial) data.replaceChildren(hint(e.message));})
				  .finally(function(){if (id===serial) read.disabled=false;});
			}
			var read=btn('读取'+titleText+'快照',list,'is-primary');
			var fold=btn(apps?'收起应用快照':'收起快照',clear);
			fold.hidden=true;
			var note=apps?'按应用、识别来源和队列分组。仅统计与本轮判定关联的当前硬件绑定，同一应用可能有多行。连接过期后数值会减少。':
				'按内网地址汇总当前有效绑定。IPv4 下行使用 NAT 转换后的目的地址。仅统计能读取硬件计数的条目，连接过期后数值可能减少。';
			return {clear:clear,panel:box('an-card'+(apps?' an-app-snapshot':''),[
				box('an-between',[title('NPU '+titleText+'快照'),box('an-flex',[fold,read])]),hint(note),data])};
		}
		var hardwareClients=hardwareSummary(false), hardwareApps=hardwareSummary(true);
		tab('流控总览','八队列 · 分类与绑定',overview);
		tab('终端行为画像','终端地址 · 24 小时趋势',box('',[devices,hardwareClients.panel,hardwareTrend()]));
		tab('时段管控策略','星期与时段 · 终端队列',box('',[timeBox,hostBox]));
		tab('应用规则中心','oaf.db · 七层调度',box('',[dbBox,catalog.panel,mapBox,rulesBox]));
		tab('实时硬件流表','PPE · QDMA 通道',flows);
		switches.setAttribute('role','tablist');
		select(0);
		var common=box('an-grid',[
			field('uplink','WAN 接入方式','select',[['auto','自动识别'],['pon','仅光口 WAN'],['ethernet','仅网口 WAN']]),
			field('wan','WAN 设备或 @逻辑接口'),field('lan','LAN 三层设备'),
			field('up','上传 kbit/s','number'),field('down','下载 kbit/s','number')
		]);
		var linkState=box('an-path'), detected=box('an-path'), detectedKey='', probeBusy=false;
		detected.hidden=true;
		function paintPath(panel,p,mode,reason,fromProbe) {
			panel.hidden=!p;
			if (!p) { panel.replaceChildren(); return; }
			var ok=p.ready && mode==='hardware';
			var label=fromProbe?'检测结果':status.running?'当前出口':'已保存的出口';
			var top=box('an-flex',[node('b','',label),tag(pathKind(p),ok)]);
			panel.replaceChildren(top);
			if (p.dev) panel.append(node('div','an-route',pathText(p)));
			if (p.reason || reason) panel.append(hint(p.reason || reason));
			if (!p.ready) return;
			if (p.covered!=null) panel.append(hint('硬件流表覆盖 '+p.covered+' / '+rows(p.outputs).length+' 个 LAN 网口。'+
				(p.shape?'':'当前上行通道仅支持选队，上传速率请保留 0。')));
			if (!fromProbe || !ok || readOnly) return;
			var controls=box('an-flex');
			function pick(d,key,name) {
				if (!d.shape || d.channel>3) return;
				var shared=key==='up'?rows(p.outputs).some(function(e){return e.qdma===d.qdma && e.channel===d.channel;}):
					p.qdma===d.qdma && p.channel===d.channel;
				if (shared) return;
				var b=btn(name+' '+d.master+' / '+d.channel,function() {
					if (busy || readOnly || detectedKey!==pathQuery()) return;
					fields['port_'+key].value=d.master;
					syncChannels();
					fields['channel_'+key].value=String(d.channel);
					success('已填入草稿，速率仍需自行设定。');
				},'an-fill');
				controls.append(b);
			}
			pick(p,'up','填入上行');
			rows(p.outputs).forEach(function(d){
				if (d.covered) pick(d,'down','填入下行 '+d.dev);
			});
			if (controls.childElementCount) panel.append(controls);
		}
		function pathQuery() {
			return JSON.stringify({uplink:fields.uplink.value,wan:fields.wan.value.trim(),lan:fields.lan.value.trim()});
		}
		function invalidateProbe() {
			probeId++; probeBusy=false; detected.hidden=true; detected.replaceChildren(); detect.disabled=busy; detectedKey='';
		}
		var detect=btn('检测出口与通道',function(){
			if (busy || probeBusy) return;
			var id=++probeId, request=pathQuery();
			probeBusy=true; detect.disabled=true; detected.hidden=false;
			detected.replaceChildren(hint('正在读取驱动的物理出口和通道…'));
			calls.probe(request).then(checkResponse).then(function(r){
				if (id!==probeId || request!==pathQuery()) return;
				if (!r.path) throw new Error('未读取到硬件端口信息。');
				detectedKey=request;
				paintPath(detected,r.path,r.offload,r.offload_reason,true);
			}).catch(function(e){ if (id===probeId) detected.replaceChildren(hint(e.message)); })
			  .finally(function(){if (id===probeId) {probeBusy=false;detect.disabled=busy;}});
		});
		[fields.uplink,fields.wan,fields.lan].forEach(function(e){e.addEventListener('input',invalidateProbe);});
		function syncChannels() {
			['up','down'].forEach(function(dir){
				var channel=fields['channel_'+dir], follow=fields['port_'+dir].value.trim()==='@auto';
				if (follow && !channel.placeholder) {
					channel.dataset.manual=channel.value;
					channel.value=''; channel.placeholder='自动';
				}
				else if (!follow && channel.placeholder) {
					channel.value=channel.dataset.manual||'0'; channel.placeholder='';
				}
				channel.disabled=busy || readOnly || follow;
			});
		}
		function followTarget(dir,caption) {
			return btn(caption,function(){
				if (busy || readOnly) return;
				fields['port_'+dir].value='@auto';
				syncChannels();
				success('已设为自动跟随，检查配置后可查看将采用的设备和通道。');
			},'an-quick');
		}
		var hardware=box('',[
			box('an-between',[hint('auto 跟随逻辑 wan。其他拨号或路由接口可填写 @internet，也可直接指定三层设备。'),detect]),
			linkState,detected,
			hint('速率 0 仅分类。开启硬件整形需填 256–10,000,000 kbit/s，取 8 的倍数。先核实物理出口及通道，单个通道限速只影响该通道。'),
			box('an-grid',[
				field('port_up','上行 GDM 设备'),field('channel_up','上行通道 0–3','number'),
				field('port_down','下行 GDM 设备'),field('channel_down','下行通道 0–3','number')]),
			readOnly ? null : box('an-flex',[followTarget('up','上行跟随出口'),followTarget('down','下行跟随出口')]),
			hint('GDM 填 @auto 可跟随当前出口，速率不变。通道不唯一或不支持整形时会暂停。手动指定设备名可恢复固定通道。'),
			hint('需要配套 AN7581 内核补丁、NPU、debugfs 和 fw4 硬件流量分载。保留原 GEM / T-CONT 映射。')
		]);
		[fields.port_up,fields.port_down].forEach(function(el){el.addEventListener('input',syncChannels);});
		var weights=field('weights','Q0 到 Q7 的相对权重，每项 1–100');
		var options=box('an-flex',presets.map(function(p){
			return btn(p[0],function(){ fields.weights.value=p[1]; success('已选择「'+p[0]+'」，保存后生效。'); });
		}));
		var weightBox=box('',[weights,options]);
		function toggleWeights() {
			weightBox.hidden=!(Number(fields.up.value)>0 || Number(fields.down.value)>0);
		}
		fields.up.addEventListener('input',toggleWeights);
		fields.down.addEventListener('input',toggleWeights);
		toggleWeights();
		var settings=box('an-card',[box('an-between',[title('AN7581 PPE 接口与调度'),field('enabled','启用 AN 智能 SQM','checkbox')]),
			common,hardware,weightBox,
			hint('权重仅用于开启整形的通道。策略更新后请用新连接验证分类与硬件绑定情况。')]);
		function request(name) {
			if (busy || readOnly) return;
			var draft=Object.assign({},config,{mode:'ppe'});
			for (var key in fields) {
				var input=fields[key];
				if (key.indexOf('channel_')===0 && fields['port_'+key.slice(8)].value.trim()==='@auto') {
					draft[key]=0;
					continue;
				}
				if (input.type==='number' && (!input.value || !input.checkValidity()))
					return problem(new Error('请检查速率和通道编号'));
				draft[key]=input.type==='checkbox'? input.checked : input.type==='number'? Number(input.value) :
					(['wan','lan','port_up','port_down'].includes(key)?input.value.trim():input.value);
			}
			for (var dir of ['up','down']) {
				var speed=draft[dir], direction=dir==='up'?'上行':'下行';
				if (speed && (speed<256 || speed%8))
					return problem(new Error(direction+'非零速率至少 256 kbit/s，且须为 8 的倍数。'));
				if (speed && !draft['port_'+dir].trim())
					return problem(new Error('启用'+direction+'整形前，请填写对应的 GDM 设备。'));
			}
			if (draft.up && draft.down && draft.port_up!=='@auto' && draft.port_up===draft.port_down)
				return problem(new Error('上行和下行不能共用同一根队列，请分别指定 GDM 设备。'));
			var payload=JSON.stringify(draft), encoder=new TextEncoder(), data=encoder.encode(payload);
			/* Escaped quotes and backslashes expand again inside the RPC string. */
			var chunked=data.length>=40960 || encoder.encode(JSON.stringify({payload:payload})).length>=40960;
			if (data.length>1048576) return problem(new Error('完整配置超过 1 MiB，请精简规则。'));
			lock(true);
			success(name==='check'?'正在核对设备和规则…':'正在应用策略…');
			var task=chunked ? sendChunks(data,name,function(p){
				success(p<100 ? '正在传输配置 '+p+'%' : '正在核对操作结果…');
			}) : calls[name](payload);
			task.then(checkWrite).then(function(r){
				if (name==='check') {
					if (!r.wan || !Number.isInteger(r.rules) || !Number.isInteger(r.domains))
						throw new Error('检查结果不完整，请重试。');
					var targets=rows(r.dirs).filter(function(d){return d.dev;}).map(function(d){
						return (d.key==='up'?'上行 ':'下行 ')+d.dev+' / 通道 '+d.channel;
					});
					success('检查通过，出口 '+(r.path&&r.path.dev?pathText(r.path):r.wan)+'，共 '+r.rules+' 条规则、'+r.domains+' 个域名。'+targets.join('，'));
				}
				else {
					if (!Number.isInteger(r.revision) || r.revision<=config.revision)
						throw new Error('配置版本未确认，请重新载入后核对。');
					config=Object.assign(draft,{revision:r.revision});
					success(r.reclassified?'已热更新七层策略，保留硬件队列与转发规则。新连接使用新策略。':
						r.retuned?'权重已更新，保留现有分类计数。':config.enabled?'已保存并应用。':'已保存，流控已停用。');
					return refresh(true);
				}
			}).catch(problem).finally(function(){ lock(false); });
		}
		var checkBtn=btn('检查配置',function(){request('check');});
		var saveBtn=btn('保存并应用',function(){request('apply');},'is-primary');
		function draw(s) {
			var n=s.npu||{}, l=s.l7||{}, db=s.db, q=rows(s.queues), active=!!s.running;
			if (s.unavailable) {
				channelView=null;
				forgetTerminals();
				flowId++;
				invalidateProbe();
				readButton.disabled=false;
				flowData.replaceChildren(hint('状态连接中断，请重新读取快照。'));
			}
			var connected=active && !!n.attached && !!n.v31 && !!(s.path && s.path.ready) && !!n.l7 && !!n.active && !!n.reported && s.offload==='hardware';
			var binds=n.l7 ? rows(n.binds) : [], decisions=rows(l.queue), dirs=rows(s.dirs);
			var shaped=active && dirs.some(function(d){return d.rate>0;});
			var appliedDb=active && l.db;
			var dbLabel=s.unavailable?'规则库状态未知':s.db_error?'oaf.db 校验异常':db?'ZOAF v'+db.version+' · '+count(db.apps)+' 应用 · '+bytes(db.bytes):'未安装 oaf.db';
			var displayDb=s.unavailable || s.db_error ? null : db;
			art.update(displayDb);
			catalog.update(displayDb);
			dbInfo.textContent=dbLabel+(db?' · '+count(db.domains)+' 域名 · '+count(db.signatures)+' 特征 · CRC32 '+Number(db.crc32).toString(16).padStart(8,'0'):'');
			drawMatches(s);
			var assigned=rows(db && db.queues);
			dbQueues.hidden=assigned.length!==8;
			dbQueues.replaceChildren();
			if (!dbQueues.hidden) {
				var missing=[];
				var items=assigned.map(function(num,q){
					if (num===0) missing.push('Q'+q);
					return box('an-chip',[dot(q),node('b','','Q'+q),text(count(num)+' 条')]);
				});
				dbQueues.append(box('an-apps',items),hint('这里列出数据库原始队列的规则数。实际流量分布取决于命中情况和调度策略。'+
					(missing.length?missing.join('、')+' 暂无直接分配的规则，可按需使用下方调度映射。':'')));
			}
			live.replaceChildren(tag(s.unavailable?'流控状态未知':active?'七层分类运行中':'流控未运行',active),
				tag(connected?'NPU 已连接 · '+pathKind(s.path)+' · '+s.path.dev:'NPU 分载未确认',connected),
				tag(appliedDb?'oaf.db · '+count(appliedDb.rules)+' 条规则生效':s.unavailable?'oaf.db 状态未知':s.db_error?'oaf.db 校验异常':db?'oaf.db 已安装':'未安装 oaf.db',!!appliedDb));
			if (s.path && s.path.kind) tabs[0].lastChild.textContent=pathKind(s.path)+' · '+s.path.dev;
			else tabs[0].lastChild.textContent='八队列 · 分类与绑定';
			tabs[1].lastChild.textContent=s.total!=null?count(s.total)+' 个地址 · 24 小时趋势':'终端地址 · 24 小时趋势';
			tabs[3].lastChild.textContent=appliedDb?count(appliedDb.apps)+' 个应用 · '+count(appliedDb.rules)+' 条规则':'oaf.db · 七层调度';
			paintPath(linkState,s.path,s.offload,s.offload_reason,false);
			var alerts=[s.problem,s.db_error].filter(Boolean);
			if (readOnly) alerts.push('当前账号仅可查看，不可修改配置。');
			if (appliedDb && (!db || appliedDb.crc32!==db.crc32))
				alerts.push('运行中的规则库与磁盘文件不一致，请重新核对并应用。');
			if (active && !connected && !s.problem) alerts.push('未确认 PPE 硬件分载，请检查 NPU、配套内核补丁和防火墙设置。');
			var nf=s.nfq||{}, notes=[];
			function differentListener(q) {
				return s.mode==='ppe' && q && q.bound && l.queue_id!=null && q.id!=null && q.id!==l.queue_id;
			}
			if ((active || s.mode==='ppe') && nf.available) {
				if (nf.main && nf.main.bound===false) alerts.push('NFQUEUE 7581 无监听，请检查七层分类器 an-sqm-l7d。');
				if (nf.dns_enabled && nf.dns && nf.dns.bound===false) alerts.push('NFQUEUE 7582 无监听，DNS 线索可能中断。');
				if (differentListener(nf.main) || (nf.dns_enabled && differentListener(nf.dns)))
					alerts.push('NFQUEUE 监听进程与分类器不一致，请检查队列占用。');
			}
			if (recent) {
				if (recent.rewind) alerts.push('新增 '+count(recent.rewind)+' 次硬件计数异常，已跳过相关速率区间。');
				if (recent.unmapped) alerts.push('新增 '+count(recent.unmapped)+' 次 PON 映射拒绝，请核对业务 VLAN 和 P-bit。');
				if (recent.partial) alerts.push('新增 '+count(recent.partial)+' 次单向硬件分载，请核对回程路径和 LAN 出口。');
				if (recent.hw) alerts.push('本次刷新新增 '+count(recent.hw)+' 次硬件错误，请检查 PPE 和内核日志。');
				if (recent.main || recent.dns) alerts.push('NFQUEUE '+(recent.main && recent.dns?'7581、7582':recent.main?'7581':'7582')+' 丢弃计数增加，请查看诊断。');
				if (recent.gone) alerts.push('分类器返回结果时有排队报文已被内核移除，请检查防火墙重载或接口切换记录。');
				if (recent.lost && (!recent.gone || recent.lost>recent.gone)) alerts.push('分类器与内核通信异常计数增加，请查看诊断。');
				if (recent.bypass) notes.push(count(recent.bypass)+' 个包旁路分类');
				if (recent.fallback) notes.push(count(recent.fallback)+' 个包无法解析');
			}
			notice.hidden=!notes.length;
			notice.textContent=notes.length?'本次刷新有 '+notes.join('、')+'，已转入 Q4。详情见「查看诊断」。':'';
			var session=active && s.session_binds, scopeKind=session && session.kind==='pon'?'光口':'网口';
			if (active && l.decisions) {
				if (session && (session.up==='0' || session.down==='0')) {
					var missingPath=session.up==='0'?(session.down==='0'?'双向':scopeKind+'上行'):'LAN 下行';
					alerts.push('本次启用后尚未读回'+missingPath+'的 PPE 绑定。短连接可能未建表，请用持续传输的新连接做双向核验。');
				} else if (!session && !sum(binds)) alerts.push('已有分类结果，尚未读回有效 PPE 绑定。请用新的有线连接核验。');
			}
			warning.hidden=!alerts.length; warning.textContent=alerts.join('　');
			var line=active?(s.lan+' ⇄ '+s.wan):(s.auto?'检测到 '+s.auto:'等待配置');
			var rates=dirs.length>=2 ? [rate(dirs[0].rate),rate(dirs[1].rate)].join(' / ') : '—';
			info.replaceChildren(
				session?metric('本次启用后的 PPE 绑定','↑ '+count(session.up)+'　↓ '+count(session.down),
					scopeKind+'上行 / LAN 下行 · 按方向计次'):metric('PPE 累计核验绑定',binds.length?count(sum(binds))+' 次':'未读取',line),
				metric('七层分类决策',count(l.decisions)+(l.decisions!=null?' 次':''),'暂缓报文 '+count(l.pending)+' · 调度覆盖 '+count(l.overrides)),
				metric('上行 / 下行整形',active?rates:'—',shaped?'每方向一个硬件通道':'仅分类时不使用队列权重'),
				metric('终端地址与规则库',s.unavailable?'—':count(s.total||0)+' 个终端地址',dbLabel+(s.unavailable?'':' · 自定义 '+count(s.rules||0)+' 条')));
			resetButton=btn('清零分类计数',function(){
				if (busy || readOnly || !status.running) return;
				lock(true);
				baseline=recent=null; samples.length=0; observed=null; channelView=null;
				calls.reset().then(checkWrite).then(function(){
					success('分类计数已清零，保留硬件及 NFQUEUE 累计计数。');
					return refresh(true);
				}).catch(problem).finally(function(){lock(false);});
			}); resetButton.disabled=readOnly || busy || !active;
			var actions=box('an-flex');
			var hardwareMeter=meter!=='decisions' && meter!=='bytes';
			var bank=hardwareMeter && scope ? (n.paths||{})[scope]||{} : n;
			if (hardwareMeter && (n.paths || scope)) {
				var selection=choice([['','全部出口'],['pon','光口上行'],['ethernet','网口上行'],['down','LAN 下行']],'硬件统计方向');
				selection.className='an-bank'; selection.value=scope;
				selection.addEventListener('change',function(){
					scope=selection.value; samples.length=0; observed=estimate(samples,status,scope);
					draw(status);
				});
				actions.append(selection);
			}
			[['binds','硬件绑定'],['hits','硬件计数命中'],['volume','NPU 字节'],['speed','NPU 采样速率'],['decisions','分类决策'],['bytes','慢路径字节']].forEach(function(mode) {
				var b=btn(mode[1],function(){meter=mode[0];draw(status);},meter===mode[0]?'is-primary':'');
				b.setAttribute('aria-pressed',meter===mode[0]?'true':'false');
				actions.append(b);
			});
			actions.append(btn(showStats?'隐藏诊断':'查看诊断',function(){showStats=!showStats;draw(status);}),resetButton);
			var values=meter==='binds'?(n.l7?rows(bank.binds):[]):meter==='hits'?(n.l7 && n.hit_capable ? rows(bank.hits) : []):
				meter==='volume'?rows(bank.bytes):meter==='speed'?(observed?observed.values:[]):meter==='decisions'?decisions:q.map(function(row){return (row.up||0)+(row.down||0);});
			var total=sum(values);
			var measured=rows(bank.bytes).length===8;
			var sampleHint=!measured?'未提供逐队列硬件字节，请检查 NET_AIROHA_FLOW_STATS 和 NPU 计数支持。':
				'基于有硬件计数的流，短连接、未计数的 DDR 条目和部分无线流量可能缺失。';
			var caption=meter==='binds'?'驱动加载以来核验成功的 PPE 绑定次数。每条连接可能双向绑定，清零分类计数不影响驱动累计值。':
				meter==='hits'?(!n.l7 || !n.hit_capable?'当前驱动未提供逐队列过包统计，无法确认实际命中。':'统计已核验绑定中观测到硬件计数非零的次数。需开启 FLOW_STATS=1 并具备硬件计数器，未观测到命中仍可能有流量。'):
				meter==='volume'?('已采样累计 '+(measured?bytes(total):'—')+'。'+sampleHint):
				meter==='speed'?(!measured?sampleHint:observed?'近 '+observed.seconds.toFixed(0)+' 秒观测均速 '+bitrate(total)+'。'+sampleHint:
					'等待下一次采样。暂停、重启或计数回退后将重新计算。'):
				meter==='decisions'?'分类器按逻辑队列统计的决策次数。能否进入硬件取决于驱动回读结果。':
				'仅统计 nft 慢路径上下行字节。硬件加速后的数据包不在此计数内，不能用于计算线路总流量。';
			if (hardwareMeter && scope && !n.paths) caption='分方向硬件计数暂不可用，请检查驱动输出。';
			var queues=box('an-card',[box('an-between',[title('Q0–Q7 队列分布'),actions]),hint(caption)]);
			queueNames.forEach(function(name,i){
				var vol=values[i], pc=total && vol?100*vol/total:0;
				var bar=node('i'); bar.style.width=pc+'%'; bar.style.backgroundColor=colors[i];
				var value=vol==null?'—':(meter==='bytes'||meter==='volume'?bytes(vol):meter==='speed'?bitrate(vol):count(vol)+' 次')+' · '+pc.toFixed(1)+'%';
				var row=box('an-row',[box('an-label',[dot(i),node('b','','Q'+i),text(name)]),
					box('an-bar',[bar]),node('span','an-num',value),
					node('span','an-weight',shaped && rows(s.weights).length===8?'权重 '+s.weights[i]:'QID '+(7-i))]);
				if (q[i]) row.title='慢路径上传 '+bytes(q[i].up)+' / 下载 '+bytes(q[i].down)+' / '+count(q[i].packets)+' 包';
				if (measured) row.title+=' · NPU '+count(bank.bytes[i])+' B · '+count(rows(bank.packets)[i])+' 包';
				queues.append(row);
			});
			var cards=[queues];
			if (showStats) {
				var details=box('an-card',[title('硬件与七层诊断'),
					hint('PPE 仅加速符合条件并完成绑定的连接。首包、例外流量和部分无线转发可能走慢路径。加密内容不会被解密。')]);
				function group(label,pairs) {
					details.append(node('b','an-subhead',label),box('an-apps',pairs.map(function(pair){
						return box('an-chip',[text(pair[0]),node('b','',count(pair[1]))]);
					})));
				}
				group('Q4 放行与分类',[['旁路放行包',active?s.bypass:null],['解析回落包',active?s.parse_fallback:null],
					['未识别决策',l.unknown],['Q4 分类决策',decisions[4]]]);
				details.append(hint('旁路和解析回落均转入 Q4，旁路计数不代表丢包。正常分类到 Q4 的决策另计，未识别的流也可由策略指定队列。'));
				if (Array.isArray(s.q4_events) && s.q4_events.length) {
					details.append(node('b','an-subhead','Q4 旁路与解析回落记录'));
					s.q4_events.slice(0,8).forEach(function(e){
						var state={absent:'无监听',bound:'已监听',mismatch:'监听不匹配',unknown:'状态未知'};
						var port=e.kind==='pon'?'光口':e.kind==='ethernet'?'网口':'接入未知';
						details.append(box('an-flex',[node('b','',e.at+' · '+port),
							text('旁路 '+count(e.bypass)+' 包 · 解析回落 '+count(e.fallback)+' 包'),
							hint('7581 '+(state[e.listener]||'状态未知')+
								(e.waiting!=null?' · 排队 '+count(e.waiting)+' 包':''))]));
					});
					details.append(hint('最近 8 次有增量的采样，按设备时间倒序。每次检查或撤下规则前采样，监听和排队状态仅反映采样当时。清零或重启设备后清除。'));
				}
				details.append(node('b','an-subhead','NFQUEUE 监听'));
				if (nf.available) {
					function queueState(label,q) {
						if (!q || typeof q.bound!=='boolean') return hint(label+' · 状态未知');
						var mismatch=differentListener(q);
						return box('an-flex',[tag(label+(mismatch?' · 监听不匹配':q.bound?' · 已监听':' · 无监听'),q.bound && !mismatch),
							q.bound?hint('等待 '+count(q.waiting)+' 包　队列丢弃 '+count(q.dropped)+'　投递丢弃 '+count(q.user_dropped)):null]);
					}
					details.append(queueState('7581 分类',nf.main),
						nf.dns_enabled ? queueState('7582 DNS',nf.dns) : hint('7582 DNS 线索未启用'),
						hint('等待数是当前快照。丢弃数从本次监听开始累计，重新绑定后重计。'));
				}
				else details.append(hint('当前无法读取内核队列状态。'));
				group('硬件驱动',[['绑定失败',n.bind_fail],['未核验',n.bind_unverified],['WDMA',n.bind_wdma],
					['延后绑定',n.deferred],['慢路径',n.slowpath],['硬件接受',n.hw_accept],['部分完成',n.hw_partial],
					['硬件错误',n.hw_error],['拒绝',n.rejected]]);
				group('按出口核验',[['PON 上行绑定',n.bind_pon],['网口上行绑定',n.bind_eth],['LAN 下行绑定',n.bind_down],
					['PON 上行命中',n.hit_capable?n.hit_pon:null],['网口上行命中',n.hit_capable?n.hit_eth:null],['LAN 下行命中',n.hit_capable?n.hit_down:null],
					['PON 映射拒绝',n.pon_unmapped],['计数异常',n.counter_rewind]]);
				details.append(hint('绑定和命中从驱动加载后累计，切换接入方式后仍保留。当前连接请查看硬件流表。'));
				details.append(node('b','an-subhead','QDMA 通道活动'),channelDetails(channelView),
					hint('硬件转发与 CPU 发包均为整条通道的总量，可能包含其他业务。逐流命中请看硬件流表。通道 0–3 可读，32 位计数回退或切口后重新采样。'));
				group('解析与重组',[['输入',l.inputs],['截断',l.truncated],['重传',l.retransmits],['缺段',l.gaps],
					['重叠冲突',l.conflicts],['淘汰',l.evictions],['缓存到期',l.expired],['DNS 报文',l.dns_packets],
					['DNS 线索',l.hints],['报文解析异常',l.malformed],['内核通信异常',l.lost],
					['其中判定时队列项已移除',l.verdict_gone],['其中接收缓冲溢出',l.netlink_overrun],
					['ECH',l.ech],['达到上限',l.limited],['排行容量溢出',l.omitted]]);
				if (l.profile_limit) group('终端画像容量',[['已记录地址',l.profile_clients],['已用记录',l.profile_used],['记录上限',l.profile_limit]]);
				group('实时媒体识别',[['上行候选包',l.media_wait],['下行探测包',l.media_replies],['连续帧确认',l.media_matched],['其中下行确认',l.media_reverse],['重复、乱序或间断后确认',l.media_recovered],['未确认',l.media_miss],['下行探测到限',l.media_limit],['候选槽冲突',l.media_busy]]);
				group('可见协议',protocols.map(function(k){return [k==='unknown'?'未识别':k.toUpperCase(),(l.protocols||{})[k]];}));
				group('终端选队',[['有 LAN 源 MAC 的决策',l.mac_present],['MAC 策略命中',l.mac_hits]]);
				group('应用关联',[['已记录判定',l.linked],['复用既有判定包',l.reused],['候选替换',l.link_evictions],['缺连接标识',l.no_ct]]);
				group('判定来源',methods.map(function(m,i){return [m,(l.methods||[])[i]];}));
				cards.push(details);
			}
			var appList=rows(s.apps).slice().sort(function(a,b){return b.flows-a.flows;});
			var apps=box('an-card',[box('an-between',[title('实时应用识别排行'),hint('按命中流数排序 · DNS 线索仅为推测')])]);
			if (appList.length) apps.append(box('an-apps',appList.map(function(a){
				var method=methods[a.method]||methods[0];
				var cat=categories[a.category] || (typeof a.category==='string'?a.category:'');
				var chip=box('an-chip',[dot(a.q),art.icon(a.id,appliedDb && appliedDb.crc32),text((cat?cat+' · ':'')+(a.name||'未识别')),node('b','','Q'+a.q),
					text(method+' · '+count(a.flows)+' 流')]);
				if (a.id && a.id<=65535) {
					chip.title='应用 ID '+a.id;
					if (!readOnly) {
						var edit=btn('调度',function(){draftFrom(a);},'an-quick');
						edit.disabled=busy; edit.setAttribute('aria-label','调度 '+a.name); chip.append(edit);
					}
				}
				return chip;
			})));
			else apps.append(hint(s.unavailable?'应用排行暂不可用。':'尚无命中。可在「应用规则中心」中添加规则或启用自有 oaf.db。'));
			cards.push(apps,hardwareApps.panel);
			overview.replaceChildren.apply(overview,cards);
			devices.replaceChildren(title('终端行为画像'),hint('每个地址显示本轮决策次数最多的三个应用。慢路径上下行与近 24 小时趋势均不含硬件分载的后续流量。最多显示 128 个地址。'));
			if (l.omitted) devices.append(hint('有 '+count(l.omitted)+' 次决策超出排行或终端画像容量。已有条目仍会累计，排行可能不完整。'));
			var clients=rows(s.clients);
			if (clients.length) clients.forEach(function(h){
				var identity=box('an-client-address',[node('b','',h.name||'未命名终端'),text(h.ip),h.mac?hint(h.mac):null]);
				var traffic=box('an-client-volume',[hint('慢路径流量'),text('↑ '+bytes(h.up)),text('↓ '+bytes(h.down))]);
				var trend=box('an-client-trend',[hint('近 24 小时'),spark(rows(h.hours))]);
				var top=box('an-client-apps',[hint('前三应用 · 分类决策')]);
				var hits=rows(h.applications).slice(0,3);
				if (hits.length) hits.forEach(function(a){
					var label=text(a.name||'未识别');
					var method=methods[a.method]||methods[0];
					label.title=label.textContent+' · '+method+(a.id?' · ID '+a.id:'');
					var item=box('an-client-hit',[dot(a.q),label,node('b','','Q'+a.q),text(count(a.flows)+' 次')]);
					if (a.inferred) label.textContent+='（含 DNS 推测 '+count(a.inferred)+' 次）';
					else if (a.method===3) label.textContent+='（DNS 推测）';
					var visual=art.icon(a.id,appliedDb && appliedDb.crc32);
					if (visual) label.prepend(visual);
					if (a.id && a.id<=65535 && !readOnly) {
						var plan=btn('调度',function(){draftFrom(a,h.ip);},'an-quick');
						plan.disabled=busy; plan.setAttribute('aria-label','为 '+h.ip+' 调度 '+a.name);
						item.append(plan);
					}
					top.append(item);
				});
				else top.append(hint('暂无分类记录'));
				devices.append(box('an-client',[identity,traffic,trend,top]));
			});
			else devices.append(hint(s.unavailable?'终端画像暂不可用。':'尚未记录到终端流量。'));
		}
		function refresh(force) {
			if (!force && (busy || loading)) return Promise.resolve();
			var id=++requestId;
			loading=true;
			return calls.status().then(checkedStatus).then(function(s){
				if (id!==requestId) return;
				receive(s);
			}).catch(function(e){
				if (id!==requestId) return;
				receive({running:false,unavailable:true,problem:'暂时无法读取服务状态，稍后自动重试。'+String(e.message||e)});
			}).finally(function(){ if (id===requestId) loading=false; });
		}
		draw(status); lock(false); flash.hidden=true;
		poll.add(function(){
			if (paused || document.hidden || !root.isConnected) { baseline=recent=null; samples.length=0; observed=null; channelView=null; return; }
			return refresh();
		}, 8);
		root.append(css,box('an-card an-head',[title('AN 智能 SQM'),live,pause]),warning,notice,flash,switches,info);
		panels.forEach(function(p){root.append(p);});
		root.append(settings,box('an-foot',[message,checkBtn,saveBtn]));
		return root;
	}
});
