'use strict';
'require view';
'require dom';
'require fs';
'require poll';
'require rpc';
'require ui';
'require uci';
'require form';

var CSS_ID = 'zte-iptv-css-v3';

function ensureStylesheet() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zte-iptv/zte-iptv.css') + '?v=7';
	document.head.appendChild(link);
}

function parseJsonSafe(text, fallback) {
	if (typeof text !== 'string')
		return fallback;
	var s = text.trim();
	if (!s)
		return fallback;
	try {
		return JSON.parse(s);
	} catch (e) {
		return fallback;
	}
}

function execIptvCtl(subcmd) {
	return fs.exec('/usr/sbin/zte-iptv-ctl', [ subcmd ]).then(function(res) {
		var code = (res && typeof res.code === 'number') ? res.code : 0;
		var out = (res && typeof res.stdout === 'string') ? res.stdout : '';
		var err = (res && typeof res.stderr === 'string') ? res.stderr.trim() : '';
		var parsed = parseJsonSafe(out, null);

		if (parsed && parsed.ok === false)
			throw new Error(parsed.error || err || ('zte-iptv-ctl ' + subcmd + ' 执行失败'));
		if (code !== 0)
			throw new Error((parsed && parsed.error) || err || out.trim() || ('zte-iptv-ctl 退出码 ' + code));

		return parsed || { ok: true, raw: out };
	});
}

var callIptvStatus = rpc.declare({
	object: 'luci.zte-iptv',
	method: 'status',
	expect: {}
});

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ],
	reject: true
});

var callUciRevert = rpc.declare({
	object: 'uci',
	method: 'revert',
	params: [ 'config' ],
	reject: true
});

function commitPackageUci(pkgName) {
	return uci.changes().then(function(changes) {
		if (!changes || !Array.isArray(changes[pkgName]) || !changes[pkgName].length)
			return null;
		return callUciCommit(pkgName);
	});
}

function revertPackageUci(pkgName) {
	return uci.changes().then(function(changes) {
		if (!changes || !Array.isArray(changes[pkgName]) || !changes[pkgName].length)
			return null;
		return callUciRevert(pkgName);
	}).catch(function() {
		return null;
	});
}

function syncUiChangesIndicator() {
	if (ui && ui.changes && typeof ui.changes.init === 'function')
		return Promise.resolve(ui.changes.init()).catch(function() {});
	return Promise.resolve();
}

function getRouterStreamOrigin(msd) {
	if (msd && msd.url_lan)
		return msd.url_lan;
	var port = (msd && msd.port) ? msd.port : 4022;
	var host = (typeof window !== 'undefined' && window.location && window.location.hostname)
		? window.location.hostname : 'immortalwrt.lan';
	return 'http://' + host + ':' + port;
}

function fmtDuration(sec) {
	var n = Math.floor(Number(sec) || 0);
	if (n <= 0)
		return '-';
	var d = Math.floor(n / 86400);
	var h = Math.floor((n % 86400) / 3600);
	var m = Math.floor((n % 3600) / 60);
	var s = n % 60;
	if (d > 0)
		return d + '天 ' + h + '小时 ' + m + '分';
	if (h > 0)
		return h + '小时 ' + m + '分 ' + s + '秒';
	if (m > 0)
		return m + '分 ' + s + '秒';
	return s + '秒';
}

function fmtBytes(bytes) {
	var b = Number(bytes) || 0;
	if (b <= 0)
		return '0 B';
	if (b >= 1073741824)
		return (b / 1073741824).toFixed(2) + ' GiB';
	if (b >= 1048576)
		return (b / 1048576).toFixed(2) + ' MiB';
	if (b >= 1024)
		return (b / 1024).toFixed(1) + ' KiB';
	return b + ' B';
}

function fmtPortSpeed(p) {
	if (!p || !p.carrier)
		return _('未插线');
	var sp = Number(p.speed) || 0;
	var dup = (p.duplex === 'half') ? 'HD' : 'FD';
	if (sp >= 1000)
		return (sp % 1000 === 0 ? (sp / 1000) + 'G' : (sp / 1000).toFixed(1) + 'G') + ' ' + dup;
	if (sp > 0)
		return sp + 'M ' + dup;
	return _('已连接');
}

function validateHexOpt60(section_id, value) {
	if (!value)
		return true;
	var cleaned = String(value).trim()
		.replace(/^0x3c:/i, '')
		.replace(/^3c:/i, '')
		.replace(/^60:/, '')
		.replace(/^0x/i, '')
		.replace(/[:\s-]+/g, '');
	if (!cleaned.length || (cleaned.length % 2) !== 0 || !/^[0-9a-fA-F]+$/.test(cleaned))
		return _('请输入偶数位十六进制字节（如 0x3c:43544349505456 或 43:54:43:49:50:54:56）');
	return true;
}

function validateReqOpts(section_id, value) {
	if (!value)
		return true;
	var parts = String(value).trim().replace(/,/g, ' ').split(/\s+/);
	for (var i = 0; i < parts.length; i++) {
		if (!/^\d+$/.test(parts[i]))
			return _('请输入以空格或逗号分隔的 DHCP Option 编号（1-254），例如：1 3 6 15 28 33 42 43 121 125');
		var code = Number(parts[i]);
		if (code < 1 || code > 254)
			return _('DHCP Option 编号必须在 1 到 254 之间');
	}
	return true;
}

function validateSendOpt(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (/^(0x[0-9a-fA-F]{1,2}|\d{1,3}|[a-zA-Z0-9_-]+):.+$/.test(s))
		return true;
	return _('格式示例：0x7d:00000000... 或 125:0000... 或 hostname:STB01');
}

function validateDnsList(section_id, value) {
	if (!value)
		return true;
	var parts = String(value).trim().replace(/,/g, ' ').split(/\s+/);
	for (var i = 0; i < parts.length; i++) {
		var m = parts[i].match(/^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/);
		if (!m || Number(m[1]) > 255 || Number(m[2]) > 255 || Number(m[3]) > 255 || Number(m[4]) > 255)
			return _('请输入有效的 IPv4 DNS 地址（多个地址用空格或逗号分隔）');
	}
	return true;
}

function validateHostPortOpt(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	var m = s.match(/^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3}):(\d{1,5})$/);
	if (!m)
		return _('请输入 IP:端口 格式（例如 10.255.1.10:8027），留空表示不指定全局默认 FCC');
	var p = Number(m[5]);
	if (Number(m[1]) > 255 || Number(m[2]) > 255 || Number(m[3]) > 255 || Number(m[4]) > 255 || p < 1 || p > 65535)
		return _('FCC 服务器 IP 或端口超出有效范围');
	return true;
}

function makeVlanValidator(viewInst, allowEmpty) {
	return function(section_id, value) {
		var s = String(value == null ? '' : value).trim();
		if (!s)
			return allowEmpty ? true : _('请输入有效的 VLAN ID (1–4094)');
		if (!/^\d+$/.test(s))
			return _('VLAN ID 必须是 1 到 4094 之间的整数');
		var vid = Number(s);
		if (vid < 1 || vid > 4094)
			return _('VLAN ID 必须在 1 到 4094 之间');
		var reserved = (viewInst && viewInst.statusData && Array.isArray(viewInst.statusData.reserved_vids))
			? viewInst.statusData.reserved_vids : [];
		if (reserved.indexOf(vid) !== -1)
			return _('VLAN %d 为内置交换机硬件传输保留通道（保留 VID：%s），请改用其他 VLAN ID').format(vid, reserved.join(', '));
		return true;
	};
}

function convertSingleStreamUrl(rawUrl, baseUrl, protoPrefix, fallbackFcc, convertRtsp) {
	var u = String(rawUrl || '').trim();
	if (!u)
		return { url: u, changed: false, kind: 'other' };

	var base = String(baseUrl || '').trim().replace(/\/+$/, '');
	if (!base)
		return { url: u, changed: false, kind: 'other' };

	var mcastMatch = u.match(/^(rtp|udp):\/\/(?:@)?([0-9]{1,3}(?:\.[0-9]{1,3}){3}:[0-9]{1,5})(?:\/)?(\?[^\s"']*)?$/i);
	if (mcastMatch) {
		var addrPort = mcastMatch[2];
		var rawQuery = mcastMatch[3] ? mcastMatch[3].slice(1) : '';
		var params = [];
		var hasFcc = false;

		if (rawQuery) {
			rawQuery.split('&').forEach(function(kv) {
				if (!kv)
					return;
				if (/^fcc=/i.test(kv))
					hasFcc = true;
				params.push(kv);
			});
		}
		if (!hasFcc && fallbackFcc)
			params.push('fcc=' + fallbackFcc);

		var prefix = (protoPrefix === 'udp') ? 'udp' : 'rtp';
		var out = base + '/' + prefix + '/' + addrPort + (params.length ? ('?' + params.join('&')) : '');
		return { url: out, changed: true, kind: 'mcast' };
	}

	if (convertRtsp && /^rtsp:\/\//i.test(u)) {
		var rest = u.replace(/^rtsp:\/\//i, '');
		return { url: base + '/rtsp/' + rest, changed: true, kind: 'rtsp' };
	}

	return { url: u, changed: false, kind: 'other' };
}

function convertPlaylistBatch(rawText, opts) {
	var text = String(rawText || '').replace(/\r\n/g, '\n').replace(/\r/g, '\n');
	var lines = text.split('\n');
	var baseUrl = opts.baseUrl || getRouterStreamOrigin(null);
	var protoPrefix = opts.protoPrefix || 'rtp';
	var fallbackFcc = (opts.fallbackFcc || '').trim();
	var convertRtsp = opts.convertRtsp !== false;

	var isExtM3u = /^\s*#EXTM3U/im.test(text) || /^\s*#EXTINF/im.test(text);
	var outLines = [];
	var mcastCount = 0;
	var rtspCount = 0;
	var currentGroup = 'IPTV';

	if (isExtM3u) {
		lines.forEach(function(line) {
			var trimmed = line.trim();
			if (!trimmed) {
				outLines.push('');
				return;
			}
			if (trimmed.charAt(0) === '#') {
				if (convertRtsp && /catchup-source="/i.test(line)) {
					line = line.replace(/catchup-source="([^"]+)"/ig, function(full, innerUrl) {
						var r = convertSingleStreamUrl(innerUrl, baseUrl, protoPrefix, '', true);
						if (r.changed) {
							rtspCount++;
							return 'catchup-source="' + r.url + '"';
						}
						return full;
					});
				}
				outLines.push(line);
				return;
			}
			var conv = convertSingleStreamUrl(trimmed, baseUrl, protoPrefix, fallbackFcc, convertRtsp);
			if (conv.changed) {
				if (conv.kind === 'mcast')
					mcastCount++;
				else if (conv.kind === 'rtsp')
					rtspCount++;
			}
			outLines.push(conv.url);
		});
	} else {
		outLines.push('#EXTM3U');
		lines.forEach(function(line) {
			var trimmed = line.trim();
			if (!trimmed)
				return;
			if (/,#genre#/i.test(trimmed)) {
				currentGroup = trimmed.split(',')[0].trim() || 'IPTV';
				return;
			}
			var commaIdx = trimmed.indexOf(',');
			if (commaIdx > 0 && /:\/\/.+/.test(trimmed.slice(commaIdx + 1))) {
				var chName = trimmed.slice(0, commaIdx).trim();
				var rawUrl = trimmed.slice(commaIdx + 1).trim();
				var conv = convertSingleStreamUrl(rawUrl, baseUrl, protoPrefix, fallbackFcc, convertRtsp);
				if (conv.changed) {
					if (conv.kind === 'mcast')
						mcastCount++;
					else if (conv.kind === 'rtsp')
						rtspCount++;
				}
				outLines.push('#EXTINF:-1 group-title="' + currentGroup.replace(/"/g, '') + '",' + chName);
				outLines.push(conv.url);
				return;
			}
			var singleConv = convertSingleStreamUrl(trimmed, baseUrl, protoPrefix, fallbackFcc, convertRtsp);
			if (singleConv.changed) {
				if (singleConv.kind === 'mcast')
					mcastCount++;
				else if (singleConv.kind === 'rtsp')
					rtspCount++;
				outLines.push('#EXTINF:-1 group-title="' + currentGroup + '",CH-' + (mcastCount + rtspCount));
				outLines.push(singleConv.url);
			} else {
				outLines.push(line);
			}
		});
	}

	return {
		output: outLines.join('\n').trim() + '\n',
		mcastCount: mcastCount,
		rtspCount: rtspCount
	};
}

var CBILanPortMulti = form.Value.extend({
	portMetaList: [],

	cfgvalue: function(section_id) {
		return L.toArray(uci.get('zte_iptv', section_id, this.option));
	},

	formvalue: function(section_id) {
		var container = (typeof document !== 'undefined') ? document.getElementById(this.cbid(section_id)) : null;
		if (!container || container.getAttribute('data-empty-scan') === '1')
			return this.cfgvalue(section_id);
		var checked = [];
		container.querySelectorAll('input[type="checkbox"][data-port]').forEach(function(chk) {
			if (chk.checked)
				checked.push(chk.getAttribute('data-port'));
		});
		return checked;
	},

	updatePortBadges: function(section_id, ports) {
		if (!Array.isArray(ports))
			return;
		this.portMetaList = ports;
		if (typeof document === 'undefined')
			return;
		var container = document.getElementById(this.cbid(section_id));
		if (!container)
			return;
		if (container.getAttribute('data-empty-scan') === '1' && ports.length > 0 && container.parentNode) {
			var rebuilt = this.renderWidget(section_id, 0, this.cfgvalue(section_id));
			container.parentNode.replaceChild(rebuilt, container);
			return;
		}
		var byName = {};
		ports.forEach(function(p) {
			if (p && p.name)
				byName[p.name] = p;
		});
		container.querySelectorAll('label.ziptv-port-check').forEach(function(lbl) {
			var chk = lbl.querySelector('input[type="checkbox"][data-port]');
			if (!chk)
				return;
			var p = byName[chk.getAttribute('data-port')];
			if (!p)
				return;
			var dot = lbl.querySelector('.ziptv-dot');
			if (dot)
				dot.className = 'ziptv-dot' + (p.carrier ? ' is-up' : '');
			var sm = lbl.querySelector('small');
			if (sm)
				sm.textContent = '(' + fmtPortSpeed(p) + ')';
		});
	},

	renderWidget: function(section_id, option_index, cfgvalue) {
		var self = this;
		var selectedList = L.toArray(cfgvalue);
		var selectedMap = {};
		selectedList.forEach(function(p) {
			selectedMap[p] = true;
		});

		var ports = Array.isArray(this.portMetaList) ? this.portMetaList : [];
		if (!ports.length) {
			var note = selectedList.length
				? _('未扫描到 br-lan 物理端口（已保留现有配置：%s），请检查网络配置或稍后刷新').format(selectedList.join(', '))
				: _('未扫描到 br-lan 物理端口，请检查网络配置或使用「纯上游 IPoE 接入」模式');
			return E('div', {
				'id': this.cbid(section_id),
				'class': 'cbi-value-field',
				'data-empty-scan': '1'
			}, [
				E('em', {}, note)
			]);
		}

		var items = ports.map(function(p) {
			var chk = E('input', {
				'type': 'checkbox',
				'data-port': p.name,
				'checked': selectedMap[p.name] ? 'checked' : null,
				'change': function() {
					self.triggerValidation(section_id);
				}
			});
			return E('label', { 'class': 'ziptv-port-check' }, [
				chk,
				E('span', { 'class': 'ziptv-dot' + (p.carrier ? ' is-up' : '') }),
				E('strong', { 'style': 'font-family:monospace;' }, p.name),
				E('small', { 'style': 'opacity:0.75;' }, '(' + fmtPortSpeed(p) + ')')
			]);
		});

		var feedback = E('div', {
			'class': 'ziptv-port-feedback',
			'style': 'margin-top:6px;font-size:12px;line-height:1.45;display:none;'
		});
		var wrap = E('div', { 'id': this.cbid(section_id) }, [
			E('div', { 'class': 'ziptv-port-selector' }, items),
			feedback
		]);
		this.updateFeedbackNode(section_id, wrap, Object.keys(selectedMap));
		return wrap;
	},

	getCurrentMode: function(section_id) {
		var modeWidget = this.section && this.section.children ?
			this.section.children.filter(function(c) { return c.option === 'mode'; })[0] : null;
		return modeWidget ? modeWidget.formvalue(section_id) : uci.get('zte_iptv', section_id, 'mode');
	},

	updateFeedbackNode: function(section_id, container, selectedVals) {
		if (!container)
			return;
		var fb = container.querySelector('.ziptv-port-feedback');
		if (!fb)
			return;
		var curMode = this.getCurrentMode(section_id);
		var selected = L.toArray(selectedVals);
		var err = this.validate(section_id, selected);

		if (err !== true) {
			fb.style.display = 'block';
			fb.style.color = '#d93025';
			fb.className = 'ziptv-port-feedback cbi-value-error';
			fb.textContent = String(err || '');
		} else if (curMode !== 'ipoe_wan_only' && selected.length === 0) {
			fb.style.display = 'block';
			fb.style.color = '#b26a00';
			fb.className = 'ziptv-port-feedback';
			fb.textContent = _('未勾选物理 LAN 口：点击应用后将自动归还已绑定端口至 br-lan（纯二层桥接将自动停用；含路由器 IPoE 认证时将自动切换为「纯上游 IPoE 接入」）。');
		} else {
			fb.style.display = 'none';
			fb.className = 'ziptv-port-feedback';
			fb.textContent = '';
		}
	},

	validate: function(section_id, value) {
		var curMode = this.getCurrentMode(section_id);
		if (curMode === 'ipoe_wan_only')
			return true;

		var selected = L.toArray(value);
		var total = Array.isArray(this.portMetaList) ? this.portMetaList.length : 0;

		if (total > 0 && selected.length >= total)
			return _('防锁死保护：br-lan 至少必须保留 1 个物理 LAN 口（共 %d 个端口，最多可选 %d 个）').format(total, Math.max(0, total - 1));
		return true;
	},

	getValidationError: function(section_id) {
		var res = this.validate(section_id, this.formvalue(section_id));
		return (res === true) ? '' : String(res || '');
	},

	isValid: function(section_id) {
		return this.getValidationError(section_id) === '';
	},

	triggerValidation: function(section_id) {
		var container = (typeof document !== 'undefined') ? document.getElementById(this.cbid(section_id)) : null;
		var selected = this.formvalue(section_id);
		this.updateFeedbackNode(section_id, container, selected);
		return this.isValid(section_id);
	},

	write: function(section_id, formvalue) {
		var vals = L.toArray(formvalue);
		if (vals.length)
			uci.set('zte_iptv', section_id, this.option, vals);
		else
			uci.unset('zte_iptv', section_id, this.option);
	},

	remove: function(section_id) {
		uci.unset('zte_iptv', section_id, this.option);
	}
});

return view.extend({
	activeTab: 'bridge',
	statusData: null,
	navEl: null,
	bridgeStatusEl: null,
	omcStatusEl: null,
	msdStatusEl: null,
	panelEls: {},
	bridgeMap: null,
	omcMap: null,
	msdMap: null,
	lanPortsOpt: null,
	m3uBaseInput: null,
	m3uFccInput: null,
	lastBlobUrl: null,
	busyAction: false,

	fetchStatus: function() {
		return callIptvStatus().then(function(st) {
			if (st && st.ok === true)
				return st;
			return execIptvCtl('status');
		}).catch(function() {
			return execIptvCtl('status');
		}).catch(function(err) {
			return {
				ok: false,
				error: err && err.message ? err.message : String(err),
				enabled: false,
				active: false,
				mode: 'ipoe_wan_only',
				wan_dev: 'pon',
				wan_candidates: [ 'pon' ],
				reserved_vids: [],
				br_lan: { all_ports: [], current_ports: [], pulled_ports: [] },
				br_iptv: { present: false, up: false, ports: [] },
				ipoe: { up: false, dns: [] },
				omcproxy: { installed: false, enabled: false, running: false, downlink_cfg: [], daemon: null },
				msd: { installed: false, enabled: false, running: false, port: 4022, daemon: null },
				pon: { available: false, datapath: { candidates: [] } }
			};
		});
	},

	load: function() {
		ensureStylesheet();
		if (typeof window !== 'undefined' && window.location && window.location.hash) {
			var h = window.location.hash.replace(/^#/, '');
			if (h === 'bridge' || h === 'omcproxy' || h === 'msd')
				this.activeTab = h;
		}
		return Promise.all([
			uci.load('zte_iptv'),
			uci.load('zte_omcproxy').catch(function() { return null; }),
			uci.load('zte_msd').catch(function() { return null; }),
			this.fetchStatus()
		]).then(function(res) {
			if (!uci.get('zte_iptv', 'main'))
				uci.add('zte_iptv', 'iptv', 'main');
			if (uci.sections('zte_omcproxy') && !uci.get('zte_omcproxy', 'main'))
				uci.add('zte_omcproxy', 'omcproxy', 'main');
			if (uci.sections('zte_msd') && !uci.get('zte_msd', 'main'))
				uci.add('zte_msd', 'msd', 'main');
			return res[3] || {};
		});
	},

	ensureTabMounted: function(tabId) {
		var self = this;
		if (!this._tabMaps || !this._tabMapSlots || this._tabMounted[tabId])
			return Promise.resolve();
		this._tabMounted[tabId] = true;
		var st = this.statusData || {};
		var mapObj = null;
		if (tabId === 'bridge') {
			this.bridgeMap = this.buildBridgeMap(st);
			mapObj = this.bridgeMap;
		} else if (tabId === 'omcproxy') {
			this.omcMap = this.buildOmcMap(st);
			mapObj = this.omcMap;
		} else if (tabId === 'msd') {
			this.msdMap = this.buildMsdMap(st);
			mapObj = this.msdMap;
		}
		this._tabMaps[tabId] = mapObj;
		if (!mapObj)
			return Promise.resolve();
		return mapObj.render().then(function(node) {
			var slot = self._tabMapSlots[tabId];
			if (slot)
				dom.content(slot, node);
		});
	},

	switchTab: function(tabId) {
		this.activeTab = tabId;
		this.ensureTabMounted(tabId);
		if (this.statusData)
			this.applyStatusSnapshot(this.statusData);
		var self = this;
		Object.keys(this.panelEls).forEach(function(k) {
			var el = self.panelEls[k];
			if (!el)
				return;
			if (k === tabId)
				el.classList.add('is-active');
			else
				el.classList.remove('is-active');
		});
	},

	renderTopNavCards: function(st) {
		var self = this;
		var enabled = Boolean(st && st.enabled);
		var active = Boolean(st && st.active);
		var mode = (st && st.mode) || 'ipoe_wan_only';
		var ipoe = (st && st.ipoe) || {};
		var brLan = (st && st.br_lan) || {};
		var brIptv = (st && st.br_iptv) || {};
		var omc = (st && st.omcproxy) || {};
		var omcD = omc.daemon || {};
		var msd = (st && st.msd) || {};
		var msdD = msd.daemon || {};

		var c1Tone = 'muted', c1Badge = _('未启用'), c1Metric = _('全端口保留于 br-lan'), c1Desc = _('上游 VLAN / IPoE 专网与物理口桥接编排');
		var pulledCnt = Array.isArray(brLan.pulled_ports) ? brLan.pulled_ports.length : 0;
		var upVlan = (st.wan_dev || 'pon') + '.' + (st.vlan_id || '45');
		if (enabled || active) {
			if (mode === 'ipoe_bridge') {
				c1Tone = brIptv.present ? 'info' : 'warn';
				c1Badge = brIptv.present ? _('二层桥接中') : _('待生效');
				c1Metric = upVlan + (st.mcast_vlan ? (' + .' + st.mcast_vlan) : '') + ' → br-iptv';
				c1Desc = _('已抽离 %d 个物理口供机顶盒直连拨号').format(pulledCnt);
			} else if (mode === 'ipoe_wan_only') {
				c1Tone = ipoe.up ? 'ok' : 'warn';
				c1Badge = ipoe.up ? _('纯上游已就绪') : _('正在拨号...');
				c1Metric = upVlan + ' · ' + (ipoe.ipaddr || _('等待 IP'));
				c1Desc = _('零网口抽离 · 100% 物理口保留在 br-lan');
			} else {
				c1Tone = ipoe.up ? 'ok' : 'warn';
				c1Badge = ipoe.up ? _('路由专网在线') : _('正在拨号...');
				c1Metric = (ipoe.ipaddr || _('等待 IP')) + ' · br-iptv(' + pulledCnt + _('口') + ')';
				c1Desc = _('独立路由表 #%d · 不抢主宽带默认网关').format(st.ip4table || 108);
			}
		}

		var c2Tone = 'muted', c2Badge = _('未启用'), c2Metric = 'zte-iptv-omcproxy', c2Desc = _('纯 fw4 内核 MFC 组播路由与 IGMPv3/MLDv2 代理');
		if (omc.running) {
			var grpCnt = Array.isArray(omcD.groups) ? omcD.groups.length : (omcD.active_groups || 0);
			c2Tone = 'ok';
			c2Badge = _('纯 fw4 运行中');
			c2Metric = (omcD.uplink || omc.uplink_cfg || 'auto') + ' → ' +
				(Array.isArray(omcD.downlinks) && omcD.downlinks.length ? omcD.downlinks.join(',') : (omc.downlink_cfg || []).join(','));
			c2Desc = _('活跃组播频道：%d 个 · IGMP Snooping 守护').format(grpCnt);
		} else if (omc.enabled) {
			c2Tone = 'warn';
			c2Badge = _('待专网就绪');
			c2Metric = (omc.uplink_cfg || 'auto') + ' → ' + ((omc.downlink_cfg || []).join(',') || 'lan');
		}

		var c3Tone = 'muted', c3Badge = _('未启用'), c3Metric = 'zte-iptv-msd :' + (msd.port || 4022), c3Desc = _('MSD 共享环形缓冲 + FCC 秒切台 + RTSP 回看 + M3U 导出');
		if (msd.running) {
			var chCnt = msdD.active_channels || 0;
			var cliCnt = msdD.active_clients || 0;
			var mbps = ((Number(msdD.total_kbps) || 0) / 1000).toFixed(2);
			c3Tone = 'ok';
			c3Badge = _('运行中 :%d').format(msd.port || 4022);
			c3Metric = getRouterStreamOrigin(msd);
			c3Desc = _('%d 路频道 / %d 客户端 · 实时码率 %s Mbps').format(chCnt, cliCnt, mbps);
		} else if (msd.enabled) {
			c3Tone = 'warn';
			c3Badge = _('待专网就绪');
		}

		var cards = [
			{ id: 'bridge', step: '1', title: _('专网桥连'), tone: c1Tone, badge: c1Badge, metric: c1Metric, desc: c1Desc },
			{ id: 'omcproxy', step: '2', title: _('组播代理'), tone: c2Tone, badge: c2Badge, metric: c2Metric, desc: c2Desc },
			{ id: 'msd', step: '3', title: _('单播转换'), tone: c3Tone, badge: c3Badge, metric: c3Metric, desc: c3Desc }
		];

		return E('div', { 'class': 'ziptv-nav-grid' }, cards.map(function(c) {
			var isActive = (self.activeTab === c.id);
			return E('div', {
				'role': 'button',
				'tabindex': '0',
				'aria-pressed': isActive ? 'true' : 'false',
				'class': 'ziptv-nav-card' + (isActive ? ' is-active' : ''),
				'click': function() { self.switchTab(c.id); },
				'keydown': function(ev) {
					if (ev.key === 'Enter' || ev.key === ' ') {
						ev.preventDefault();
						self.switchTab(c.id);
					}
				}
			}, [
				E('div', { 'class': 'ziptv-nav-top' }, [
					E('span', { 'class': 'ziptv-nav-title' }, [
						E('span', { 'class': 'ziptv-nav-step' }, c.step),
						E('span', {}, c.title)
					]),
					E('span', { 'class': 'ziptv-pill ziptv-pill-' + c.tone }, c.badge)
				]),
				E('div', { 'class': 'ziptv-nav-metric' }, c.metric),
				E('div', { 'class': 'ziptv-nav-desc' }, c.desc)
			]);
		}));
	},

	fillVlanInput: function(optionName, vid) {
		var id = 'widget.cbid.zte_iptv.main.' + optionName;
		var el = (typeof document !== 'undefined') ? document.getElementById(id) : null;
		if (el) {
			el.value = String(vid);
			el.dispatchEvent(new Event('input', { bubbles: true }));
			el.dispatchEvent(new Event('change', { bubbles: true }));
			ui.addTimeLimitedNotification(null, E('p', _('已将 VLAN %s 填入「%s」，点击下方「应用专网桥连」即可生效。').format(
				String(vid), optionName === 'mcast_vlan' ? _('独立组播 VLAN ID') : _('IPTV 业务 VLAN ID'))), 3000, 'notice');
		} else {
			uci.set('zte_iptv', 'main', optionName, String(vid));
		}
	},

	renderOltHintBar: function(st) {
		var self = this;
		var pon = (st && st.pon) || {};
		if (!pon.available)
			return E('span', {});

		var dp = pon.datapath || {};
		var ponSt = pon.status || {};
		var drv = ponSt.driver || {};
		var pond = ponSt.pond || {};
		var flows = Array.isArray(dp.candidates) ? dp.candidates : [];

		var onuState = drv.onu_state || '-';
		var isReady = Boolean(dp.service_ready || drv.service_ready === '1');

		var seenVidRole = {};
		var chips = [];

		flows.forEach(function(f) {
			var vid = Number(f.vlan_id);
			if (!isFinite(vid) || vid < 1 || vid > 4094)
				return;
			var isMc = Boolean(f.multicast);
			var key = vid + ':' + (isMc ? 'mc' : 'uc');
			if (seenVidRole[key])
				return;
			seenVidRole[key] = true;

			var uniVid = Number(f.uni_vid) || 0;
			var aniVid = Number(f.ani_vid) || 0;
			var xlateNote = (uniVid > 0 && aniVid > 0 && uniVid !== aniVid)
				? (' · UNI ' + uniVid + '↔ANI ' + aniVid) : '';

			chips.push(E('span', { 'class': 'ziptv-vlan-chip' }, [
				E('span', {
					'class': 'ziptv-pill ' + (isMc ? 'ziptv-pill-warn' : 'ziptv-pill-info'),
					'style': 'padding:0 6px;font-size:11px;'
				}, isMc ? _('组播') : _('单播')),
				E('strong', { 'style': 'font-family:monospace;' }, 'VLAN ' + vid),
				E('small', { 'style': 'opacity:0.75;' },
					'GEM ' + (f.gem_id || '-') + (f.vlan_act_str ? (' · ' + f.vlan_act_str) : '') + xlateNote),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action ziptv-mini-btn',
					'click': function() {
						self.fillVlanInput(isMc ? 'mcast_vlan' : 'vlan_id', vid);
					}
				}, isMc ? _('设为组播 VLAN') : _('设为业务 VLAN')),
				(aniVid >= 1 && aniVid <= 4094 && aniVid !== vid) ? E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral ziptv-mini-btn',
					'click': function() {
						self.fillVlanInput(isMc ? 'mcast_vlan' : 'vlan_id', aniVid);
					}
				}, _('填局端 ANI %d').format(aniVid)) : '',
				!isMc ? E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral ziptv-mini-btn',
					'click': function() {
						self.fillVlanInput('mcast_vlan', vid);
					}
				}, _('设为组播')) : ''
			]));
		});

		var extraUc = Array.isArray(pond.vlan_ids) ? pond.vlan_ids : [];
		var extraMc = Array.isArray(pond.multicast_vlan_ids) ? pond.multicast_vlan_ids : [];
		extraUc.forEach(function(v) {
			var vid = Number(v);
			if (vid >= 1 && vid <= 4094 && !seenVidRole[vid + ':uc']) {
				seenVidRole[vid + ':uc'] = true;
				chips.push(E('span', { 'class': 'ziptv-vlan-chip' }, [
					E('strong', { 'style': 'font-family:monospace;' }, 'VLAN ' + vid),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-action ziptv-mini-btn',
						'click': function() { self.fillVlanInput('vlan_id', vid); }
					}, _('设为业务 VLAN'))
				]));
			}
		});
		extraMc.forEach(function(v) {
			var vid = Number(v);
			if (vid >= 1 && vid <= 4094 && !seenVidRole[vid + ':mc']) {
				seenVidRole[vid + ':mc'] = true;
				chips.push(E('span', { 'class': 'ziptv-vlan-chip' }, [
					E('span', { 'class': 'ziptv-pill ziptv-pill-warn', 'style': 'padding:0 6px;font-size:11px;' }, _('组播')),
					E('strong', { 'style': 'font-family:monospace;' }, 'VLAN ' + vid),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-action ziptv-mini-btn',
						'click': function() { self.fillVlanInput('mcast_vlan', vid); }
					}, _('设为组播 VLAN'))
				]));
			}
		});

		return E('div', { 'class': 'ziptv-olt-bar' }, [
			E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px;' }, [
				E('div', { 'style': 'font-size:12px;font-weight:600;' }, [
					_('OLT 下发数据通路识别 (zte-ponctl datapath)：'),
					E('span', {
						'class': 'ziptv-pill ' + (isReady ? 'ziptv-pill-ok' : 'ziptv-pill-muted'),
						'style': 'margin-left:6px;padding:0 7px;font-size:11px;'
					}, onuState + (isReady ? ' · Datapath Ready' : ''))
				]),
				E('small', { 'style': 'opacity:0.75;' },
					_('点击按钮可一键填入下方表单（请避开主宽带 PPPoE 上网 VLAN）'))
			]),
			chips.length ? E('div', { 'class': 'ziptv-olt-flows' }, chips) :
				E('small', { 'style': 'opacity:0.75;' },
					_('暂未捕获到 OLT OMCI/OAM 下发的业务 VLAN（光口进入 O5 状态后自动呈现）'))
		]);
	},

	renderBridgeStatusCard: function(st) {
		var self = this;
		var enabled = Boolean(st && st.enabled);
		var active = Boolean(st && st.active);
		var mode = (st && st.mode) || 'ipoe_wan_only';
		var ipoe = (st && st.ipoe) || {};
		var brLan = (st && st.br_lan) || {};
		var brIptv = (st && st.br_iptv) || {};

		var allPorts = Array.isArray(brLan.all_ports) ? brLan.all_ports : [];
		var portChips = allPorts.map(function(p) {
			return E('span', { 'class': 'ziptv-port-chip' + (p.in_iptv ? ' is-iptv' : '') }, [
				E('span', { 'class': 'ziptv-dot' + (p.carrier ? ' is-up' : '') }),
				E('span', {}, p.name + (p.in_iptv ? ' → br-iptv' : ' · br-lan')),
				p.carrier ? E('small', { 'style': 'opacity:0.75;' }, fmtPortSpeed(p)) : ''
			]);
		});

		var ipoeMainText, ipoeSubNodes;
		if (!enabled && !active) {
			ipoeMainText = _('专网通道未启用');
			ipoeSubNodes = [ E('div', {}, _('支持「零抽口纯上游接入」、「IPoE 路由绑定口」与「二层 VLAN 桥接」三种拓扑')) ];
		} else if (mode === 'ipoe_bridge' && !st.bridge_router_ipoe) {
			var bridgeDesc = (st.wan_dev || 'pon') + '.' + (st.vlan_id || '-');
			if (st.mcast_vlan)
				bridgeDesc += ' + ' + (st.wan_dev || 'pon') + '.' + st.mcast_vlan;
			ipoeMainText = bridgeDesc;
			ipoeSubNodes = [
				E('div', {}, _('二层透明桥接 (proto=none)，双 VLAN 时组播与单播 VLAN 之间由 nftables 网桥规则互相隔离，单播仍由 NPU 硬件转发')),
				E('div', {}, _('下挂机顶盒以自身物理 MAC 直连完成 Option 60 / Option 125 认证'))
			];
		} else {
			var isPppoe = (st.auth_type === 'pppoe' || ipoe.proto === 'pppoe');
			var protoTag = isPppoe ? 'PPPoE' : ((st.auth_type === 'static_unauth' || ipoe.proto === 'static') ? _('静态 IP') : 'IPoE/DHCP');
			ipoeMainText = ipoe.ipaddr ? (ipoe.ipaddr + (ipoe.mask ? ('/' + ipoe.mask) : '')) :
				(isPppoe ? _('等待 PPPoE 专网拨号上线...') : _('等待获取专网 IPv4...'));
			var dnsStr = (Array.isArray(ipoe.dns) && ipoe.dns.length) ? ipoe.dns.join(', ') : '-';
			var macStr = ipoe.macaddr ? (' · MAC: ' + ipoe.macaddr) : '';
			ipoeSubNodes = [
				E('div', {}, _('协议：%s · 网关：%s · 接口：%s%s').format(protoTag, ipoe.gateway || '-', ipoe.device || '-', macStr)),
				E('div', {}, _('专网 DNS：%s').format(dnsStr)),
				E('div', {}, isPppoe ?
					_('独立路由表 #%d：%d 条活跃路由 · 在线：%s').format(
						st.ip4table || 108, ipoe.table_routes || 0, fmtDuration(ipoe.uptime)) :
					_('独立路由表 #%d：%d 条活跃路由 (Option 121: %d 条) · 在线：%s').format(
						st.ip4table || 108, ipoe.table_routes || 0, ipoe.opt121_count || 0, fmtDuration(ipoe.uptime)))
			];
		}

		var briptvMembers = Array.isArray(brIptv.ports) && brIptv.ports.length ? brIptv.ports.join(', ') : _('无（全屋共享 br-lan）');
		var headerBtns = [];
		if (enabled && (mode !== 'ipoe_bridge' || st.bridge_router_ipoe) && st.auth_type !== 'static_unauth') {
			headerBtns.push(E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-action',
				'click': ui.createHandlerFn(self, function() {
					return execIptvCtl('renew').then(function() {
						ui.addTimeLimitedNotification(null, E('p',
							st.auth_type === 'pppoe' ?
								_('已向 IPTV PPPoE 专网接口发送重新拨号请求。') :
								_('已向 IPTV IPoE 接口发送 DHCP 重新拨号请求（含动态时间戳刷新）。')), 3000, 'notice');
						return self.refreshStatus(false);
					});
				})
			}, _('重新拨号')));
		}
		headerBtns.push(E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-neutral',
			'click': ui.createHandlerFn(self, function() { return self.refreshStatus(false); })
		}, _('刷新状态')));

		return E('div', { 'class': 'ziptv-status-card' }, [
			E('div', { 'class': 'ziptv-header' }, [
				E('div', { 'class': 'ziptv-title-row' }, [
					E('div', { 'class': 'ziptv-title' }, _('专网桥连实时状态'))
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, headerBtns)
			]),
			E('div', { 'class': 'ziptv-grid' }, [
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('上游 VLAN / IPoE 专网状态')),
					E('div', { 'class': 'ziptv-tile-main' }, ipoeMainText),
					E('div', { 'class': 'ziptv-tile-sub' }, ipoeSubNodes)
				]),
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('物理网口归属与防锁死监控')),
					E('div', { 'class': 'ziptv-tile-main' },
						brIptv.present ? ('br-iptv: ' + briptvMembers) : _('未建 br-iptv（100% 物理口在 br-lan）')),
					E('div', { 'class': 'ziptv-tile-sub' }, [
						brIptv.present ? E('div', {},
							(brIptv.ipaddr ? (_('专网地址：') + brIptv.ipaddr + ' · ') : '') +
							'IGMP Snooping: ' + (brIptv.igmp_snooping ? _('已开启') : _('关闭')) +
							(brIptv.multicast_querier !== undefined ?
								(' · Querier: ' + (brIptv.multicast_querier ? _('已开启') : _('关闭'))) : '')) : '',
						portChips.length ? E('div', { 'class': 'ziptv-ports-row' }, portChips) : ''
					])
				])
			]),
			this.renderOltHintBar(st)
		]);
	},

	renderOmcStatusCard: function(st) {
		var self = this;
		var omc = (st && st.omcproxy) || {};
		var d = omc.daemon || {};
		var groups = Array.isArray(d.groups) ? d.groups : [];

		var groupTable = '';
		if (omc.running && groups.length) {
			groupTable = E('table', { 'class': 'ziptv-mini-table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, _('组播组地址')),
					E('th', {}, _('协议')),
					E('th', {}, _('活跃源数')),
					E('th', {}, _('下游订阅网桥数')),
					E('th', {}, _('内核 MFC 转发包数')),
					E('th', {}, _('已转发流量'))
				])),
				E('tbody', {}, groups.map(function(g) {
					return E('tr', {}, [
						E('td', { 'style': 'font-family:monospace;font-weight:600;' }, g.group || '-'),
						E('td', {}, String(g.family || 'ipv4').toUpperCase()),
						E('td', {}, String(g.sources || 0)),
						E('td', {}, String(g.subscribers || 0)),
						E('td', {}, String(g.packets || 0)),
						E('td', {}, fmtBytes(g.bytes || 0))
					]);
				}))
			]);
		}

		return E('div', { 'class': 'ziptv-status-card' }, [
			E('div', { 'class': 'ziptv-header' }, [
				E('div', { 'class': 'ziptv-title-row' }, [
					E('div', { 'class': 'ziptv-title' }, _('组播代理实时状态 (zte-iptv-omcproxy · 纯 fw4 引擎)')),
					E('span', {
						'class': 'ziptv-pill ' + (omc.running ? 'ziptv-pill-ok' : (omc.enabled ? 'ziptv-pill-warn' : 'ziptv-pill-muted'))
					}, omc.running ? _('运行中 · PID ') + (d.pid || '-') : (omc.enabled ? _('待专网就绪') : _('未启用')))
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;align-items:center;' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-action',
						'click': ui.createHandlerFn(self, function() { return self.handleRouterSingleCablePreset(); })
					}, _('一键光猫拨号单线复用 (WAN + IGMPv2)')),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-neutral',
						'click': ui.createHandlerFn(self, function() { return self.refreshStatus(false); })
					}, _('刷新状态'))
				])
			]),
			E('div', { 'class': 'ziptv-grid' }, [
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('上游组播入站接口 (VIF #0)')),
					E('div', { 'class': 'ziptv-tile-main' }, [ String(omc.running ? (d.uplink || '-') : (omc.uplink_cfg || 'auto')) ]),
					E('div', { 'class': 'ziptv-tile-sub' },
						_('严格隔离公网 WAN，自动支持独立组播 VLAN · 在线：%s').format(fmtDuration(d.uptime)))
				]),
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('下游组播分发网桥')),
					E('div', { 'class': 'ziptv-tile-main' }, [ String(
						omc.running && Array.isArray(d.downlinks) && d.downlinks.length
							? d.downlinks.join(', ')
							: ((omc.downlink_cfg || []).join(', ') || 'lan')) ]),
					E('div', { 'class': 'ziptv-tile-sub' },
						_('IGMPv%d + 快速离组：%s · 自动拦截 239.255.255.250 SSDP 泄漏').format(
							d.igmp_version || 2, d.quickleave ? _('开启') : _('关闭')))
				]),
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('活跃组播流统计')),
					E('div', { 'class': 'ziptv-tile-main' }, _('%d 个活跃组播组').format(groups.length)),
					E('div', { 'class': 'ziptv-tile-sub' },
						omc.running
							? _('当下游有线机顶盒或播放器发起 IGMP 加组后实时显示内核转发速率')
							: _('提示：若主要用手机 / Wi-Fi / Apple TV 看电视，更推荐使用第 3 页「单播转换」避免无线组播风暴'))
				])
			]),
			groupTable
		]);
	},

	renderMsdStatusCard: function(st) {
		var self = this;
		var msd = (st && st.msd) || {};
		var d = msd.daemon || {};
		var channels = Array.isArray(d.channels) ? d.channels : [];
		var baseUrl = getRouterStreamOrigin(msd);

		var chTable = '';
		if (msd.running && channels.length) {
			chTable = E('table', { 'class': 'ziptv-mini-table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, _('频道组播组')),
					E('th', {}, _('流状态')),
					E('th', {}, _('并发客户端')),
					E('th', {}, _('实时码率')),
					E('th', {}, _('累计输出'))
				])),
				E('tbody', {}, channels.map(function(ch) {
					var isFcc = (ch.mode === 'fcc_burst' || ch.mode === 'fcc_sync');
					return E('tr', {}, [
						E('td', { 'style': 'font-family:monospace;font-weight:600;' }, ch.group || '-'),
						E('td', {}, E('span', {
							'class': 'ziptv-pill ' + (isFcc ? 'ziptv-pill-info' : 'ziptv-pill-ok')
						}, isFcc ? _('FCC 快速单播突发') : _('组播稳态分发'))),
						E('td', {}, String(ch.clients || 0)),
						E('td', {}, ((Number(ch.kbps) || 0) / 1000).toFixed(2) + ' Mbps'),
						E('td', {}, fmtBytes(ch.bytes || 0))
					]);
				}))
			]);
		}

		var mcastIf = d.mcast_iface || 'any';
		var igmpIf = d.igmp_iface || mcastIf;
		var ucastIf = d.ucast_iface || 'any';
		var hasSepIgmp = !!(d.igmp_iface && d.igmp_iface !== d.mcast_iface);

		return E('div', { 'class': 'ziptv-status-card' }, [
			E('div', { 'class': 'ziptv-header' }, [
				E('div', { 'class': 'ziptv-title-row' }, [
					E('div', { 'class': 'ziptv-title' }, _('单播转换实时状态 (zte-iptv-msd · MSD 环形缓冲 + FCC + RTSP)')),
					E('span', {
						'class': 'ziptv-pill ' + (msd.running ? 'ziptv-pill-ok' : (msd.enabled ? 'ziptv-pill-warn' : 'ziptv-pill-muted'))
					}, msd.running ? (_('运行中 · :%d').format(msd.port || 4022)) : (msd.enabled ? _('待专网就绪') : _('未启用')))
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
					msd.running ? E('a', {
						'class': 'btn cbi-button cbi-button-action',
						'href': baseUrl + '/status',
						'target': '_blank',
						'rel': 'noopener noreferrer'
					}, _('打开 /status 监控页')) : '',
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-neutral',
						'click': ui.createHandlerFn(self, function() { return self.refreshStatus(false); })
					}, _('刷新状态'))
				])
			]),
			E('div', { 'class': 'ziptv-grid' }, [
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('HTTP 播放入口与 URL 规则')),
					E('div', { 'class': 'ziptv-tile-main' }, baseUrl),
					E('div', { 'class': 'ziptv-tile-sub', 'style': 'font-family:monospace;font-size:11.5px;' }, [
						E('div', {}, baseUrl + '/rtp/239.x.x.x:端口?fcc=IP:端口'),
						E('div', {}, baseUrl + '/rtsp/10.x.x.x:554/时移回看路径')
					])
				]),
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' },
						hasSepIgmp
							? _('三通道接口绑定 (组播 / IGMP / 单播)')
							: _('双通道接口绑定 (组播 / 单播分离)')),
					E('div', { 'class': 'ziptv-tile-main' },
						msd.running
							? (hasSepIgmp
								? (mcastIf + ' / ' + igmpIf + ' / ' + ucastIf)
								: (mcastIf + ' / ' + ucastIf))
							: _('自动跟随专网通道')),
					E('div', { 'class': 'ziptv-tile-sub' },
						msd.running
							? _('环形缓冲：%d KiB · 预热突发：%d KiB · 在线：%s').format(
								d.ring_kb || 0, d.precache_kb || 0, fmtDuration(d.uptime))
							: _('双 VLAN 下自动将组播绑定至组播 VLAN，FCC/RTSP 绑定至 IPoE 单播专网口，亦可独立指定 IGMP 上行口'))
				]),
				E('div', { 'class': 'ziptv-tile' }, [
					E('div', { 'class': 'ziptv-tile-label' }, _('实时吞吐与并发流')),
					E('div', { 'class': 'ziptv-tile-main' },
						_('%d 路频道 · %d 个客户端 · %s Mbps').format(
							d.active_channels || 0, d.active_clients || 0,
							((Number(d.total_kbps) || 0) / 1000).toFixed(2))),
					E('div', { 'class': 'ziptv-tile-sub' },
						_('同频道多终端共享单个环形缓冲区，自动剥离 12B RTP 头输出纯净 MPEG-TS'))
				])
			]),
			chTable
		]);
	},

	renderM3uConverterCard: function(st) {
		var self = this;
		var msd = (st && st.msd) || {};
		var defaultBase = getRouterStreamOrigin(msd);
		var defaultFcc = uci.get('zte_msd', 'main', 'default_fcc') || '';

		var baseInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'value': defaultBase
		});
		var protoSelect = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'rtp' }, '/rtp/239.x.x.x:port（推荐，兼容 rtp2httpd/msd_lite）'),
			E('option', { 'value': 'udp' }, '/udp/239.x.x.x:port（兼容老旧 udpxy 播放器）')
		]);
		var fccInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'value': defaultFcc,
			'placeholder': _('可选：补充 ?fcc=10.x.x.x:8027')
		});
		var rtspCheck = E('input', { 'type': 'checkbox', 'checked': 'checked' });

		this.m3uBaseInput = baseInput;
		this.m3uFccInput = fccInput;

		var srcArea = E('textarea', {
			'class': 'ziptv-m3u-textarea',
			'placeholder': _('在此粘贴组播 M3U 列表或「频道名,rtp://239.x.x.x:端口」文本...')
		});
		var dstArea = E('textarea', {
			'class': 'ziptv-m3u-textarea',
			'readonly': 'readonly',
			'placeholder': _('点击下方「一键转换为 HTTP 播放列表」后生成可直接导入 APTV / TiviMate / Kodi / VLC 的 M3U 内容...')
		});
		var statSpan = E('span', { 'class': 'ziptv-pill ziptv-pill-muted' }, _('等待输入组播源'));

		var dlLink = E('a', {
			'class': 'btn cbi-button cbi-button-apply',
			'download': 'zte-iptv-unicast.m3u',
			'href': '#',
			'style': 'text-decoration:none;',
			'click': function(ev) {
				if (!dstArea.value && srcArea.value && srcArea.value.trim())
					runConvert();
				if (!dstArea.value) {
					ev.preventDefault();
					ui.addNotification(null, E('p', _('请先粘贴并转换组播列表后再下载。')), 'warning');
				}
			}
		}, _('下载 .m3u 文件'));

		var updateDownloadBlob = function(content) {
			if (typeof Blob === 'undefined' || typeof URL === 'undefined' || !URL.createObjectURL)
				return;
			if (self.lastBlobUrl)
				URL.revokeObjectURL(self.lastBlobUrl);
			var b = new Blob([ content ], { type: 'text/plain;charset=utf-8' });
			self.lastBlobUrl = URL.createObjectURL(b);
			dlLink.setAttribute('href', self.lastBlobUrl);
		};

		var runConvert = function() {
			var raw = srcArea.value;
			if (!raw || !raw.trim()) {
				ui.addNotification(null, E('p', _('请先粘贴原始组播 M3U 或 TXT 列表，或点击「填入示例源」体验。')), 'warning');
				return;
			}
			var res = convertPlaylistBatch(raw, {
				baseUrl: baseInput.value,
				protoPrefix: protoSelect.value,
				fallbackFcc: fccInput.value,
				convertRtsp: rtspCheck.checked
			});
			dstArea.value = res.output;
			updateDownloadBlob(res.output);
			statSpan.className = 'ziptv-pill ziptv-pill-ok';
			statSpan.textContent = _('已转换 %d 个组播频道 · %d 条 RTSP 回看源').format(res.mcastCount, res.rtspCount);
		};

		var filePicker = E('label', {
			'class': 'btn cbi-button cbi-button-neutral',
			'style': 'margin:0;cursor:pointer;'
		}, [
			_('导入本地 .m3u/.txt 文件'),
			E('input', {
				'type': 'file',
				'accept': '.m3u,.m3u8,.txt',
				'style': 'display:none;',
				'change': function(ev) {
					var f = ev.target.files && ev.target.files[0];
					if (!f)
						return;
					var reader = new FileReader();
					reader.onload = function(e) {
						srcArea.value = String(e.target.result || '');
						runConvert();
					};
					reader.readAsText(f, 'UTF-8');
				}
			})
		]);

		return E('div', { 'class': 'ziptv-m3u-box' }, [
			E('div', { 'class': 'ziptv-header', 'style': 'margin-bottom:2px;' }, [
				E('div', { 'class': 'ziptv-title-row' }, [
					E('div', { 'class': 'ziptv-title' }, _('内置 M3U / TXT 组播源一键转 HTTP 导出工具')),
					statSpan
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
					filePicker,
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-neutral',
						'click': function() {
							srcArea.value =
								'#EXTM3U\n' +
								'#EXTINF:-1 group-title="超清" catchup="default" catchup-source="rtsp://10.255.20.8:554/pltv/88888888/224/100001.smil",综合 4K\n' +
								'rtp://239.77.0.1:5146?fcc=10.255.14.1:8027\n' +
								'#EXTINF:-1 group-title="超清",体育高清\n' +
								'udp://@239.77.0.15:5146\n';
							runConvert();
						}
					}, _('填入示例源'))
				])
			]),
			E('div', { 'class': 'ziptv-m3u-controls' }, [
				E('div', { 'class': 'ziptv-m3u-field' }, [ E('label', {}, _('路由器单播地址前缀')), baseInput ]),
				E('div', { 'class': 'ziptv-m3u-field' }, [ E('label', {}, _('输出路径格式')), protoSelect ]),
				E('div', { 'class': 'ziptv-m3u-field' }, [ E('label', {}, _('默认补充 FCC 服务器（可选）')), fccInput ])
			]),
			E('label', { 'style': 'display:inline-flex;align-items:center;gap:7px;font-size:12.5px;cursor:pointer;' }, [
				rtspCheck,
				E('span', {}, _('同时将播放列表与 catchup-source 中的 rtsp:// 回看地址转换为路由器 /rtsp/... 代理路径'))
			]),
			E('div', { 'class': 'ziptv-m3u-panes' }, [
				E('div', { 'class': 'ziptv-m3u-field' }, [
					E('label', {}, _('原始组播 M3U 或「频道名,rtp://...」列表')),
					srcArea
				]),
				E('div', { 'class': 'ziptv-m3u-field' }, [
					E('label', {}, _('转换后 HTTP 单播 M3U 列表')),
					dstArea
				])
			]),
			E('div', { 'style': 'display:flex;justify-content:flex-end;gap:8px;flex-wrap:wrap;' }, [
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					'click': runConvert
				}, _('一键转换为 HTTP 播放列表')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral',
					'click': function() {
						if (!dstArea.value)
							runConvert();
						if (!dstArea.value)
							return;
						dstArea.focus();
						dstArea.select();
						if (navigator.clipboard && navigator.clipboard.writeText) {
							navigator.clipboard.writeText(dstArea.value).then(function() {
								ui.addTimeLimitedNotification(null, E('p', _('已复制转换后的 M3U 列表到剪贴板。')), 2500, 'notice');
							});
						} else {
							ui.addTimeLimitedNotification(null, E('p', _('已全选转换结果，可按 Ctrl+C / Cmd+C 复制。')), 2500, 'notice');
						}
					}
				}, _('复制转换结果')),
				dlLink
			])
		]);
	},

	applyStatusSnapshot: function(st) {
		this.statusData = st;
		if (this.lanPortsOpt && this.activeTab === 'bridge' && st && st.br_lan && Array.isArray(st.br_lan.all_ports))
			this.lanPortsOpt.updatePortBadges('main', st.br_lan.all_ports);
		if (this.navEl)
			dom.content(this.navEl, this.renderTopNavCards(st));
		if (this.activeTab === 'bridge' && this.bridgeStatusEl)
			dom.content(this.bridgeStatusEl, this.renderBridgeStatusCard(st));
		else if (this.activeTab === 'omcproxy' && this.omcStatusEl)
			dom.content(this.omcStatusEl, this.renderOmcStatusCard(st));
		else if (this.activeTab === 'msd' && this.msdStatusEl)
			dom.content(this.msdStatusEl, this.renderMsdStatusCard(st));
	},

	refreshStatus: function(isPoll) {
		var self = this;
		if (this.busyAction)
			return Promise.resolve();
		if (isPoll && typeof document !== 'undefined') {
			if (document.hidden)
				return Promise.resolve();
			var act = document.activeElement;
			if (act && (act.tagName === 'INPUT' || act.tagName === 'TEXTAREA' || act.tagName === 'SELECT'))
				return Promise.resolve();
		}
		return this.fetchStatus().then(function(st) {
			self.applyStatusSnapshot(st);
		});
	},

	runMapApply: function(mapObj, pkgName, ctlSubcmd, modalTitle, modalBody, okMsg) {
		var self = this;
		if (!mapObj || this.busyAction)
			return Promise.resolve();

		this.busyAction = true;
		return mapObj.save(function() {
			uci.set(pkgName, 'main', 'enabled', '1');
		}, true).then(function() {
			ui.showModal(modalTitle, [ E('p', { 'class': 'spinning' }, modalBody) ], 'cbi-modal');
			/*
			 * Commit only the target package via ubus uci.commit so rpcd flushes
			 * its per-session delta (/var/run/rpcd/uci-<sid>/) into /etc/config/
			 * before CLI zte-iptv-ctl reads it, without uci.apply()'s rollback
			 * timer race, zero-delta NO_DATA rejection, or cross-package bleed.
			 */
			return commitPackageUci(pkgName);
		}).then(function() {
			return execIptvCtl(ctlSubcmd);
		}).then(function(ctlRes) {
			ui.hideModal();
			self.busyAction = false;
			var noticeMsg = okMsg;
			if (ctlRes && ctlRes.action === 'disabled_no_ports') {
				var rp1 = (Array.isArray(ctlRes.restored_ports) && ctlRes.restored_ports.length)
					? ctlRes.restored_ports.join(', ') : _('无需迁移（端口已在 br-lan）');
				noticeMsg = _('未勾选绑定物理 LAN 口，已将端口 [%s] 归还至 br-lan 并自动停用纯二层专网桥连。').format(rp1);
			} else if (ctlRes && ctlRes.action === 'downgraded_wan_only') {
				var rp2 = (Array.isArray(ctlRes.restored_ports) && ctlRes.restored_ports.length)
					? ctlRes.restored_ports.join(', ') : _('无需迁移（端口已在 br-lan）');
				noticeMsg = _('未勾选绑定物理 LAN 口，已将端口 [%s] 归还至 br-lan 并自动切换为「纯上游 IPoE 接入」。').format(rp2);
			}
			ui.addTimeLimitedNotification(null, E('p', noticeMsg), 3500, 'notice');
			uci.unload(pkgName);
			return Promise.all([
				uci.load(pkgName),
				syncUiChangesIndicator(),
				self.fetchStatus()
			]).then(function(res) {
				var st = res[2];
				return mapObj.load().then(function() {
					return mapObj.renderContents();
				}).catch(function() {}).then(function() {
					if (pkgName === 'zte_msd' && st && st.msd) {
						if (self.m3uBaseInput)
							self.m3uBaseInput.value = getRouterStreamOrigin(st.msd);
						if (self.m3uFccInput)
							self.m3uFccInput.value = uci.get('zte_msd', 'main', 'default_fcc') || '';
					}
					self.applyStatusSnapshot(st);
				});
			});
		}).catch(function(err) {
			ui.hideModal();
			self.busyAction = false;
			syncUiChangesIndicator();
			self.refreshStatus(false).catch(function() {});
			var msg = (err && err.message) ? err.message : String(err || _('请检查标红字段'));
			ui.addNotification(null, E('p', _('应用失败：%s').format(msg)), 'warning');
		});
	},

	handleRouterSingleCablePreset: function() {
		var self = this;
		if (this.busyAction)
			return Promise.resolve();

		this.busyAction = true;
		if (!uci.get('zte_omcproxy', 'main'))
			uci.add('zte_omcproxy', 'omcproxy', 'main');
		uci.set('zte_omcproxy', 'main', 'enabled', '1');
		uci.set('zte_omcproxy', 'main', 'uplink', 'wan');
		uci.set('zte_omcproxy', 'main', 'downlink', [ 'lan' ]);
		uci.set('zte_omcproxy', 'main', 'igmp_version', '2');
		uci.set('zte_omcproxy', 'main', 'quickleave', '1');
		uci.set('zte_omcproxy', 'main', 'snooping_guard', '1');

		ui.showModal(_('正在一键配置光猫拨号单线复用'), [
			E('p', { 'class': 'spinning' }, _('正在绑定主宽带 WAN 上游、br-lan 下游、强制 IGMPv2 与网桥 Snooping 并重载组播代理，请稍候...'))
		], 'cbi-modal');

		return uci.save().then(function() {
			return commitPackageUci('zte_omcproxy');
		}).then(function() {
			return execIptvCtl('apply-omc');
		}).then(function() {
			ui.hideModal();
			self.busyAction = false;
			ui.addTimeLimitedNotification(null, E('p', _('已一键启用光猫拨号单线复用（WAN → br-lan，强制 IGMPv2 + 快速离组 + 网桥 Snooping）。')), 4000, 'notice');
			uci.unload('zte_omcproxy');
			return Promise.all([
				uci.load('zte_omcproxy'),
				syncUiChangesIndicator(),
				self.fetchStatus()
			]).then(function(res) {
				var st = res[2];
				var p = self.omcMap
					? self.omcMap.load().then(function() { return self.omcMap.renderContents(); }).catch(function() {})
					: Promise.resolve();
				return p.then(function() { self.applyStatusSnapshot(st); });
			});
		}).catch(function(err) {
			ui.hideModal();
			self.busyAction = false;
			syncUiChangesIndicator();
			self.refreshStatus(false).catch(function() {});
			ui.addNotification(null, E('p', _('一键配置失败：%s').format(err && err.message ? err.message : String(err))), 'warning');
		});
	},

	runStopService: function(pkgName, ctlSubcmd, okMsg) {
		var self = this;
		if (this.busyAction)
			return;
		this.busyAction = true;
		ui.showModal(_('正在停用服务'), [ E('p', { 'class': 'spinning' }, _('正在停止守护进程并清理 fw4 动态规则，请稍候...')) ], 'cbi-modal');
		execIptvCtl(ctlSubcmd).then(function() {
			return revertPackageUci(pkgName);
		}).then(function() {
			ui.hideModal();
			self.busyAction = false;
			ui.addTimeLimitedNotification(null, E('p', okMsg), 3000, 'notice');
			uci.unload(pkgName);
			return Promise.all([ uci.load(pkgName), syncUiChangesIndicator() ]).then(function() {
				return self.refreshStatus(false);
			});
		}).catch(function(err) {
			ui.hideModal();
			self.busyAction = false;
			syncUiChangesIndicator();
			ui.addNotification(null, E('p', _('操作失败：%s').format(err && err.message ? err.message : String(err))), 'error');
		});
	},

	handleDisableBridge: function() {
		var self = this;
		if (this.busyAction)
			return;

		var pulled = (this.statusData && this.statusData.br_lan && Array.isArray(this.statusData.br_lan.pulled_ports))
			? this.statusData.br_lan.pulled_ports : [];
		var portHint = pulled.length ? pulled.join(', ') : _('所有曾抽出的绑定端口');

		ui.showModal(_('确认停用专网桥连并归还端口'), [
			E('p', {}, _('停用后将执行完全可逆清理：')),
			E('ul', { 'style': 'margin:6px 0 14px 20px;line-height:1.6;' }, [
				E('li', {}, [ _('将端口 [%s] 100%% 归还至主网桥 br-lan（完整保留 VLAN 后缀）；').format(portHint) ]),
				E('li', {}, _('移除独立网桥 br-iptv、pon.<VLAN> 子接口、策略路由表与全部 zte_iptv_* 配置段；')),
				E('li', {}, _('绝不污染用户原有的 lan / wan 网络设置。'))
			]),
			E('div', { 'class': 'button-row' }, [
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral',
					'click': function() { ui.hideModal(); }
				}, _('取消')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-reset',
					'click': function() {
						if (self.busyAction)
							return;
						self.busyAction = true;
						ui.showModal(_('正在停用并归还端口'), [
							E('p', { 'class': 'spinning' }, _('正在将端口归还至 br-lan 并清理专网配置，请稍候...'))
						], 'cbi-modal');
						execIptvCtl('disable').then(function(res) {
							return revertPackageUci('zte_iptv').then(function() { return res; });
						}).then(function(res) {
							ui.hideModal();
							self.busyAction = false;
							var restored = (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
								? res.restored_ports.join(', ') : _('无需迁移（端口已在 br-lan）');
							ui.addTimeLimitedNotification(null, E('p', {}, [ _('已停用专网桥连，端口归还结果：%s。').format(restored) ]), 3500, 'notice');
							uci.unload('zte_iptv');
							return Promise.all([
								uci.load('zte_iptv'),
								syncUiChangesIndicator(),
								self.fetchStatus()
							]).then(function(r) {
								var st = r[2];
								var reloadMap = self.bridgeMap
									? self.bridgeMap.load().then(function() { return self.bridgeMap.renderContents(); }).catch(function() {})
									: Promise.resolve();
								return reloadMap.then(function() {
									self.applyStatusSnapshot(st);
								});
							});
						}).catch(function(err) {
							ui.hideModal();
							self.busyAction = false;
							syncUiChangesIndicator();
							ui.addNotification(null, E('p', _('停用失败：%s').format(err && err.message ? err.message : String(err))), 'error');
						});
					}
				}, _('确认停用并归还端口'))
			])
		], 'cbi-modal');
	},

	buildBridgeMap: function(st) {
		var self = this;
		var m = new form.Map('zte_iptv', null, null);
		var s = m.section(form.NamedSection, 'main', 'iptv', _('专网通道与物理口桥接配置'));
		s.anonymous = true;
		s.addremove = false;

		s.tab('basic', _('基础拓扑与 VLAN'));
		s.tab('auth', _('专网拨号与认证 (IPoE / PPPoE)'));
		s.tab('subnet', _('专网子网与路由隔离'));

		var ipoeDeps = [
			{ mode: 'ipoe_wan_only' },
			{ mode: 'ipoe_route' },
			{ mode: 'ipoe_bridge', bridge_router_ipoe: '1' }
		];
		var dhcpDeps = [];
		[ 'none', 'ascii', 'hex', 'auth' ].forEach(function(at) {
			ipoeDeps.forEach(function(d) {
				dhcpDeps.push(Object.assign({ auth_type: at }, d));
			});
		});

		var o;
		o = s.taboption('basic', form.ListValue, 'mode', _('专网接入拓扑模式'),
			_('支持 IPoE / PPPoE / 静态 IP 等专网拨号（在「专网拨号与认证」页切换）。若无需插运营商机顶盒、只用全屋 Wi-Fi/Apple TV/电视 App 观看，强烈推荐「纯上游专网接入」（不占用任何物理 LAN 口）；若有专用机顶盒需要插线，可选择「路由拨号绑定口」或「二层桥接透传」。'));
		o.value('ipoe_wan_only', _('纯上游专网 / 组播接入（IPoE / PPPoE，不抽离物理 LAN 口，100% 保留于 br-lan）'));
		o.value('ipoe_route', _('路由拨号 + br-iptv 物理口绑定（IPoE / PPPoE + 独立专网子网与策略路由）'));
		o.value('ipoe_bridge', _('二层 VLAN 桥接透传（机顶盒直连拨号 + 双 VLAN 组播桥）'));
		o.default = 'ipoe_wan_only';
		o.rmempty = false;

		var autoWan = (st && st.wan_dev) || 'pon';
		var wanCands = (st && Array.isArray(st.wan_candidates)) ? st.wan_candidates : [ autoWan ];
		o = s.taboption('basic', form.Value, 'wan_dev', _('上游父接口'),
			_('留空自动识别光口 pon 或物理 WAN 口（当前识别：%s），自动建立 %s.<VLAN> 802.1q 子接口。').format(autoWan, autoWan));
		o.value('', _('自动识别 (%s)').format(autoWan));
		wanCands.forEach(function(dev) {
			if (dev)
				o.value(dev, dev);
		});
		o.default = '';
		o.rmempty = true;

		o = s.taboption('basic', form.Value, 'vlan_id', _('IPTV 业务 VLAN ID'),
			_('运营商 IPTV 单播/IPoE 业务 VLAN ID（1–4094，常见如 43、45、85；上方 OLT 识别栏支持一键填入）。'));
		o.datatype = 'range(1,4094)';
		o.validate = makeVlanValidator(self, false);
		o.placeholder = '45';
		o.rmempty = false;

		o = s.taboption('basic', form.ListValue, 'vlan_prio', _('802.1p 优先级 (PCP)'));
		o.value('', _('默认（不修改 0）'));
		for (var p = 0; p <= 7; p++)
			o.value(String(p), _('优先级 %d').format(p) + (p === 4 || p === 5 ? _('（IPTV 常用）') : ''));
		o.default = '';
		o.rmempty = true;

		o = s.taboption('basic', form.Value, 'mcast_vlan', _('独立组播 VLAN ID（可选）'),
			_('双 VLAN 地区（如单播 VLAN 45 + 独立组播 VLAN 85/4000）在此填入组播 VLAN；桥接模式下会自动将双 VLAN 同时接入 br-iptv，两个 VLAN 之间用 nftables 网桥规则防环（不用 isolate=1，以免整个网桥退出 NPU 硬件转发）。'));
		o.datatype = 'range(1,4094)';
		o.validate = makeVlanValidator(self, true);
		o.placeholder = _('留空表示单 VLAN 混合承载');
		o.rmempty = true;

		o = s.taboption('basic', form.ListValue, 'mcast_prio', _('组播 VLAN 802.1p 优先级'));
		o.value('', _('默认（不修改）'));
		for (var mp = 0; mp <= 7; mp++)
			o.value(String(mp), _('优先级 %d').format(mp));
		o.default = '';
		o.rmempty = true;
		o.depends({ mcast_vlan: /\d+/ });

		var allPorts = (st && st.br_lan && Array.isArray(st.br_lan.all_ports)) ? st.br_lan.all_ports : [];
		o = s.taboption('basic', CBILanPortMulti, 'lan_ports', _('绑定到 br-iptv 的物理 LAN 口'),
			_('支持多选；防锁死机制强制至少保留 1 个物理口在 br-lan。切换回「纯上游 IPoE 接入」或停用时原端口将 100% 自动归还 br-lan。'));
		o.portMetaList = allPorts;
		o.rmempty = true;
		o.depends('mode', 'ipoe_route');
		o.depends('mode', 'ipoe_bridge');
		this.lanPortsOpt = o;

		o = s.taboption('basic', form.Flag, 'bridge_router_ipoe', _('桥接同时启用路由器旁路拨号 (IPoE / PPPoE)'),
			_('开启后，除了绑定口下挂机顶盒直连二层透传外，路由器自身也会在 br-iptv 上按「专网拨号与认证」页配置（IPoE / PPPoE / 静态 IP）获取专网地址（进 108 路由表 + 独立防火墙隔离域），实现机顶盒看电视与全屋 FCC/RTSP 单播转换兼得。'));
		o.default = '0';
		o.depends('mode', 'ipoe_bridge');

		o = s.taboption('basic', form.Flag, 'bridge_igmp_snooping', _('二层桥接启用 IGMP Snooping'),
			_('默认关闭（纯二层透传，且关闭网桥自带查询器），与原厂光猫桥接一致，可避免双 VLAN 组播或局端 OLT 查询器场景下直播黑屏。仅在 br-iptv 绑定多个 LAN 口且需按端口隔离组播流时开启；开启后仍会自动关闭自带 Querier 并将上游 VLAN 固定为组播路由口。'));
		o.default = '0';
		o.rmempty = false;
		o.depends('mode', 'ipoe_bridge');

		o = s.taboption('basic', form.Value, 'macaddr', _('上游克隆 / 独立 MAC 地址'),
			_('可选：指定 IPTV 专网子接口的独立单播 MAC（例如克隆原装机顶盒 MAC，或为 WAN + IPTV 双 PPPoE 拨号指定独立源 MAC 避免 BRAS 同 MAC 会话冲突）。PPPoE 模式下留空且开启「自动生成独立源 MAC」时会自动派生固定 MAC。'));
		o.datatype = 'macaddr';
		o.placeholder = 'AA:BB:CC:DD:EE:FF';
		o.rmempty = true;
		ipoeDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.DummyValue, '_bridge_pure_note', _('纯二层桥接提示'));
		o.depends({ mode: 'ipoe_bridge', bridge_router_ipoe: '0' });
		o.renderWidget = function() {
			return E('div', { 'style': 'padding:8px 12px;border-radius:6px;background:rgba(37,99,235,0.08);font-size:13px;' },
				_('当前为纯二层透传桥接，源 MAC 与 DHCP Option 60/125 或 PPPoE 拨号均由下挂机顶盒直接发出；若希望由路由器拨号，请在上一页勾选「桥接同时启用路由器旁路拨号」或改选纯上游/路由拨号模式。'));
		};

		o = s.taboption('auth', form.ListValue, 'auth_type', _('专网获取地址 / 拨号方式'));
		o.value('none', _('IPoE 无认证纯 DHCP（不附加自定义 Option 60）'));
		o.value('ascii', _('IPoE 明文 ASCII Option 60 (vendorid)'));
		o.value('hex', _('IPoE 十六进制 Hex Option 60 (0x3c:...)'));
		o.value('auth', _('IPoE 账号 + 密码自动封装 Option 60（支持明文 / MD5 / TLV 模板）'));
		o.value('pppoe', _('PPPoE 账号密码拨号（独立专网会话 + 隔离路由表，不抢占主宽带）'));
		o.value('static_unauth', _('免拨号静态专网 IP（适用于纯组播或固定静态专网）'));
		o.default = 'none';
		ipoeDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.Value, 'pppoe_user', _('PPPoE 专网拨号账号'),
			_('运营商下发的 IPTV 专网 PPPoE 用户名（持久化保存至 zte_iptv，重启及应用配置后不会丢失）。'));
		o.placeholder = 'iptv12345678@iptv';
		o.rmempty = true;
		o.validate = function(section_id, value) {
			if (!value || !String(value).trim())
				return _('PPPoE 拨号模式必须填写 IPTV 专网账号');
			return true;
		};
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'pppoe' }, d)); });

		o = s.taboption('auth', form.Value, 'pppoe_pass', _('PPPoE 专网拨号密码'));
		o.password = true;
		o.rmempty = true;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'pppoe' }, d)); });

		o = s.taboption('auth', form.Flag, 'pppoe_auto_mac', _('自动为 IPTV 子接口派生独立源 MAC（推荐）'),
			_('主宽带与 IPTV 在同一物理光口同时 PPPoE 双拨时，共用物理口 MAC 易被 BRAS 判为重复会话导致掉线。开启后在「上游克隆 / 独立 MAC 地址」留空时自动基于光口 MAC 与 VLAN ID 确定性派生合法单播 MAC（每次重启恒定不变）；若您已手填克隆 MAC，则以手填值为准。'));
		o.default = '1';
		o.rmempty = false;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'pppoe' }, d)); });

		o = s.taboption('auth', form.ListValue, 'pppoe_mcast_mode', _('单 VLAN PPPoE 组播承载接口'),
			_('仅在「独立组播 VLAN ID」留空时生效（若已填写独立组播 VLAN，组播会自动走独立组播 VLAN）。多数地区组播直接随 PPPoE 接口下发；若局端 OLT（如华为 MA5800）仅在裸 802.1q VLAN 层嗅探 IGMP、忽略 PPPoE 隧道内 IGMP，请切换为「裸走下层 802.1q VLAN 子接口」。'));
		o.value('pppoe', _('跟随 PPPoE 专网会话接口 (pppoe-zte_iptv_wan，默认)'));
		o.value('vlan', _('裸走下层 802.1q VLAN 子接口 (pon.<VLAN>，PPPoE 承载单播/FCC)'));
		o.default = 'pppoe';
		o.rmempty = false;
		o.depends({ mode: 'ipoe_wan_only', auth_type: 'pppoe' });
		o.depends({ mode: 'ipoe_route', auth_type: 'pppoe' });

		o = s.taboption('auth', form.Value, 'pppoe_service', _('PPPoE 服务名 / AC Name（可选）'),
			_('多数地区留空即可，仅在运营商要求指定 PPPoE Service Name 时填写。'));
		o.rmempty = true;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'pppoe' }, d)); });

		o = s.taboption('auth', form.Value, 'pppoe_mtu', _('PPPoE 接口 MTU（可选）'),
			_('留空由 netifd 自动协商（常见 1492 / 1480），范围 576–1500。'));
		o.datatype = 'range(576,1500)';
		o.placeholder = '1492';
		o.rmempty = true;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'pppoe' }, d)); });

		o = s.taboption('auth', form.Value, 'static_ipaddr', _('静态专网 IPv4 地址'));
		o.datatype = 'ip4addr("nomask")';
		o.placeholder = '10.254.253.2';
		o.depends({ mode: 'ipoe_wan_only', auth_type: 'static_unauth' });
		o.depends({ mode: 'ipoe_route', auth_type: 'static_unauth' });

		o = s.taboption('auth', form.Value, 'static_netmask', _('静态专网子网掩码'));
		o.datatype = 'ip4addr("nomask")';
		o.placeholder = '255.255.255.252';
		o.depends({ mode: 'ipoe_wan_only', auth_type: 'static_unauth' });
		o.depends({ mode: 'ipoe_route', auth_type: 'static_unauth' });

		o = s.taboption('auth', form.Value, 'static_gateway', _('静态专网网关（可选）'));
		o.datatype = 'ip4addr("nomask")';
		o.placeholder = _('纯组播免网关可留空');
		o.rmempty = true;
		o.depends({ mode: 'ipoe_wan_only', auth_type: 'static_unauth' });
		o.depends({ mode: 'ipoe_route', auth_type: 'static_unauth' });

		o = s.taboption('auth', form.Value, 'vendorid', _('明文 Option 60 (Vendor Class ID)'));
		o.placeholder = 'CTCIPTV';
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'ascii' }, d)); });

		o = s.taboption('auth', form.Value, 'opt60_hex', _('十六进制 Option 60 载荷'),
			_('支持粘贴抓包获取的十六进制字节（带或不带 0x3c: 前缀、冒号或空格分隔均可）。'));
		o.placeholder = '0x3c:43544349505456...';
		o.validate = validateHexOpt60;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'hex' }, d)); });

		o = s.taboption('auth', form.ListValue, 'auth_algo', _('账号密码封装算法'));
		o.value('plain', _('明文模板拼接（{vendor}|{user}|{pass} 等占位符）'));
		o.value('md5_pass', _('MD5(密码) 模板（{md5_pass}）'));
		o.value('md5_user_pass', _('MD5(账号+密码) 模板（{md5_user_pass}）'));
		o.value('tlv_md5', _('电信/中兴/华为二进制 TLV + MD5(账号+密码)'));
		o.value('tlv_plain', _('二进制 TLV 明文子选项 (Sub-Opt 1=账号, 2=密码)'));
		o.default = 'plain';
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'auth' }, d)); });

		o = s.taboption('auth', form.Value, 'auth_vendor', _('厂商标识前缀 ({vendor})'));
		o.placeholder = 'CTCIPTV';
		o.default = 'CTCIPTV';
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'auth' }, d)); });

		o = s.taboption('auth', form.Value, 'auth_user', _('IPTV 业务账号 ({user})'));
		o.placeholder = 'itv12345678@iptv';
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'auth' }, d)); });

		o = s.taboption('auth', form.Value, 'auth_pass', _('IPTV 业务密码 ({pass})'));
		o.password = true;
		ipoeDeps.forEach(function(d) { o.depends(Object.assign({ auth_type: 'auth' }, d)); });

		o = s.taboption('auth', form.Value, 'auth_template', _('Option 60 拼接模板'),
			_('支持变量：{vendor}、{user}、{pass}、{md5_pass}、{md5_user_pass}、{md5_colon}、{mac}、{mac_raw}、{ts}（重新拨号时自动刷新时间戳）。'));
		o.placeholder = '{vendor}|{user}|{pass}';
		o.default = '{vendor}|{user}|{pass}';
		[ 'plain', 'md5_pass', 'md5_user_pass' ].forEach(function(alg) {
			ipoeDeps.forEach(function(d) {
				o.depends(Object.assign({ auth_type: 'auth', auth_algo: alg }, d));
			});
		});

		o = s.taboption('auth', form.Value, 'hostname', _('Option 12 主机名 (Hostname)'));
		o.placeholder = 'ZTE-STB';
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.Value, 'clientid', _('Option 61 客户端标识 (Client ID)'));
		o.placeholder = '01:aa:bb:cc:dd:ee:ff';
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.Flag, 'clientid_clone_mac', _('自动将克隆 MAC 同步为 Option 61'));
		o.default = '0';
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.Value, 'reqopts', _('Option 55 请求参数列表 (reqopts)'));
		o.placeholder = '1 3 6 15 28 33 42 43 121 125 249';
		o.validate = validateReqOpts;
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.Flag, 'strict_reqopts', _('严格替换默认 Option 55 (-o)'));
		o.default = '0';
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('auth', form.DynamicList, 'sendopts', _('自定义附加 DHCP 发送项 (sendopts)'),
			_('支持 Option 125 (0x7d:0000...)、Option 43 等任意附加项。'));
		o.placeholder = '0x7d:00000000...';
		o.validate = validateSendOpt;
		dhcpDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('subnet', form.Value, 'ip4table', _('策略路由表编号 (ip4table)'),
			_('默认使用 108 号独立路由表承载 IPTV 网关与 Option 121 路由（内置防漏流阻断路由），绝不抢占主宽带默认路由或串入代理隧道。'));
		o.datatype = 'range(1,252)';
		o.default = '108';
		ipoeDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('subnet', form.Flag, 'sync_opt121_main', _('同步 Option 121 专网静态路由至主路由表'),
			_('开启后将运营商下发的非默认专网静态路由（如 10.x.x.0/16 时移/FCC 服务器网段）同步到主表并放行 lan -> zte_iptv_wan 转发，确保全屋设备与 zte-iptv-msd 顺畅访问专网单播服务器。'));
		o.default = '0';
		ipoeDeps.forEach(function(d) { o.depends(d); });

		o = s.taboption('subnet', form.Value, 'lan_ipaddr', _('br-iptv 专网网关 IPv4'));
		o.datatype = 'ip4addr("nomask")';
		o.default = '192.168.88.1';
		o.rmempty = false;
		o.depends('mode', 'ipoe_route');

		o = s.taboption('subnet', form.Value, 'lan_netmask', _('br-iptv 子网掩码'));
		o.datatype = 'ip4addr("nomask")';
		o.value('255.255.255.0', '255.255.255.0 (/24)');
		o.value('255.255.255.128', '255.255.255.128 (/25)');
		o.default = '255.255.255.0';
		o.rmempty = false;
		o.depends('mode', 'ipoe_route');

		o = s.taboption('subnet', form.Flag, 'dhcp_enable', _('开启 br-iptv 独立 DHCP 地址池'));
		o.default = '1';
		o.depends('mode', 'ipoe_route');

		o = s.taboption('subnet', form.Value, 'dhcp_start', _('DHCP 起始偏移'));
		o.datatype = 'uinteger';
		o.default = '100';
		o.depends({ mode: 'ipoe_route', dhcp_enable: '1' });

		o = s.taboption('subnet', form.Value, 'dhcp_limit', _('DHCP 地址数量'));
		o.datatype = 'uinteger';
		o.default = '100';
		o.depends({ mode: 'ipoe_route', dhcp_enable: '1' });

		o = s.taboption('subnet', form.Value, 'dhcp_leasetime', _('DHCP 租期'));
		o.default = '12h';
		o.depends({ mode: 'ipoe_route', dhcp_enable: '1' });

		o = s.taboption('subnet', form.Flag, 'pass_iptv_dns', _('自动向 br-iptv 下发专网 DNS (Option 6)'));
		o.default = '1';
		o.depends({ mode: 'ipoe_route', dhcp_enable: '1' });

		o = s.taboption('subnet', form.Value, 'custom_dns', _('自定义专网 DNS 覆盖（可选）'));
		o.placeholder = '10.x.x.x';
		o.validate = validateDnsList;
		o.depends({ mode: 'ipoe_route', dhcp_enable: '1' });

		return m;
	},

	buildOmcMap: function() {
		var m = new form.Map('zte_omcproxy', null, null);
		var s = m.section(form.NamedSection, 'main', 'omcproxy', _('组播代理参数配置 (zte-iptv-omcproxy)'));
		s.anonymous = true;
		s.addremove = false;

		var o;
		o = s.option(form.Value, 'uplink', _('上游组播接口'),
			_('推荐保持「自动跟随」：存在独立组播 VLAN 时优先绑定 zte_iptv_mcast，否则自动绑定 zte_iptv_wan（专网未开启时安全待机，绝不误绑公网 WAN）。支持直接填写物理/VLAN 接口名（如 pon.85）。'));
		o.value('auto', _('自动跟随 IPTV 专网通道（推荐）'));
		o.value('zte_iptv_mcast', _('独立组播 VLAN 接口 (zte_iptv_mcast)'));
		o.value('zte_iptv_wan', _('IPTV 专网 IPoE 接口 (zte_iptv_wan)'));
		o.value('wan', _('主宽带 WAN 接口 (单线复用手工指定)'));
		o.default = 'auto';
		o.rmempty = false;

		o = s.option(form.MultiValue, 'downlink', _('下游组播分发网桥'),
			_('可按需勾选：若机顶盒插在 br-iptv 绑定口请勾选专网桥；若全屋有线设备在主网段直接看原生组播请勾选全屋 br-lan。'));
		o.value('lan', _('全屋主网桥 (br-lan)'));
		o.value('zte_iptv_lan', _('IPTV 独立专网桥 (br-iptv)'));
		o.default = 'lan';
		o.rmempty = false;

		o = s.option(form.ListValue, 'igmp_version', _('上游 IGMP 协议版本'),
			_('默认强制 IGMPv2（光猫拨号单线复用及绝大多数国内 OLT 兼容性最佳，可避免直播几秒后卡顿）；仅当运营商要求 SSM 源特定组播时再切换为 IGMPv3。'));
		o.value('2', _('强制 IGMPv2（推荐，兼容光猫拨号与老旧 OLT）'));
		o.value('3', _('IGMPv3（支持 SSM 源特定组播）'));
		o.default = '2';

		o = s.option(form.Flag, 'quickleave', _('开启 IGMP 快速离组 (Fast Leave)'),
			_('下游机顶盒换台发送 Leave 时立即回收上一频道内核转发项，避免多路 4K 组播流短暂叠加挤占带宽。'));
		o.default = '1';

		o = s.option(form.Flag, 'snooping_guard', _('自动守护下游网桥 IGMP Snooping'),
			_('启动时自动确保下游网桥开启 multicast_snooping=1，防止组播帧在网桥内退化为全端口广播冲击 Wi-Fi。'));
		o.default = '1';

		o = s.option(form.ListValue, 'ipv6_scope', _('IPv6 MLDv1/v2 组播代理范围'),
			_('若当地运营商同时提供 IPv6 组播源（ff0e::/16 等），可按需开启 MLD 代理；纯 IPv4 组播保持关闭即可。'));
		o.value('none', _('关闭（仅代理 IPv4 IGMP 组播）'));
		o.value('global', _('全球范围 (Global ff0e::/16)'));
		o.value('organization', _('机构范围 (Organization-Local ff08::/16)'));
		o.value('site', _('站点范围 (Site-Local ff05::/16)'));
		o.default = 'none';

		o = s.option(form.Value, 'query_interval', _('下游 IGMP 普遍查询间隔（秒）'));
		o.datatype = 'range(10,600)';
		o.default = '60';

		o = s.option(form.Value, 'robustness', _('IGMP 健壮性系数 (Robustness)'));
		o.datatype = 'range(1,7)';
		o.default = '2';

		return m;
	},

	buildMsdMap: function() {
		var m = new form.Map('zte_msd', null, null);
		var s = m.section(form.NamedSection, 'main', 'msd', _('单播转换双擎参数配置 (zte-iptv-msd)'));
		s.anonymous = true;
		s.addremove = false;

		s.tab('hub', _('监听与 MSD 环形缓冲'));
		s.tab('fcc_rtsp', _('FCC 秒切台与 RTSP 回看'));

		var o;
		o = s.taboption('hub', form.Value, 'port', _('HTTP 监听端口'));
		o.datatype = 'port';
		o.default = '4022';
		o.rmempty = false;

		o = s.taboption('hub', form.ListValue, 'bind_scope', _('HTTP 监听范围'));
		o.value('all', _('全网段监听 0.0.0.0（全屋 br-lan 与 br-iptv 均可访问）'));
		o.value('lan', _('仅全屋主网段 br-lan 监听'));
		o.value('iptv', _('仅专网 br-iptv 监听'));
		o.default = 'all';

		o = s.taboption('hub', form.Value, 'mcast_iface', _('上游组播入站接口 (Multicast IF)'),
			_('自动模式优先绑定独立组播 VLAN (zte_iptv_mcast)，其次绑定 zte_iptv_wan（专网未开启时安全待机，不回退公网 WAN）；也可手动填入 br-iptv 或 pon.85。'));
		o.value('auto', _('自动跟随（优先独立组播 VLAN）'));
		o.value('zte_iptv_mcast', _('独立组播 VLAN 接口 (zte_iptv_mcast)'));
		o.value('zte_iptv_wan', _('IPTV 专网 IPoE 接口 (zte_iptv_wan)'));
		o.value('br-iptv', _('专网桥接设备 (br-iptv)'));
		o.value('wan', _('主宽带 WAN 接口 (单线复用手工指定)'));
		o.default = 'auto';

		o = s.taboption('hub', form.Value, 'ucast_iface', _('上游 FCC / RTSP 单播接口 (Unicast IF)'),
			_('在「单播 45 + 组播 85」双 VLAN 场景下，FCC 秒切台与 RTSP 时移回看必须走拿到 IPoE IP 的单播口（自动模式锁定 zte_iptv_wan 且防火墙严格限缩临时端口 32000–52063）。'));
		o.value('auto', _('自动跟随（锁定 IPoE 单播口 zte_iptv_wan）'));
		o.value('zte_iptv_wan', _('IPTV 专网 IPoE 接口 (zte_iptv_wan)'));
		o.default = 'auto';

		o = s.taboption('hub', form.Value, 'igmp_iface', _('独立 IGMP 上行接口 (IGMP Control IF)'),
			_('默认跟随上游组播接口；在部分双 VLAN 线路（如联通华为 OLT 要求从单播 VLAN 上行发 IGMP 报告、从组播 VLAN 下行收组播流）时，可设为 zte_iptv_wan 或手动填入设备名（如 pon.524），系统自动放行该接口入站 IGMP Query 且严禁回退公网 WAN。'));
		o.value('auto', _('自动跟随组播接收接口（默认）'));
		o.value('zte_iptv_wan', _('IPTV 专网 IPoE 接口 (zte_iptv_wan)'));
		o.value('zte_iptv_mcast', _('独立组播 VLAN 接口 (zte_iptv_mcast)'));
		o.value('br-iptv', _('专网桥接设备 (br-iptv)'));
		o.default = 'auto';

		o = s.taboption('hub', form.ListValue, 'igmp_version', _('IGMP 上行协议版本'),
			_('按需在生效的 IGMP 上行接口上写入内核 force_igmp_version；部分双 VLAN 华为 OLT 仅识别 IGMPv2 报告时可设为强制 IGMPv2。'));
		o.value('0', _('跟随系统默认（自动协商）'));
		o.value('2', _('强制 IGMPv2'));
		o.value('3', _('强制 IGMPv3'));
		o.default = '0';

		o = s.taboption('hub', form.ListValue, 'profile', _('环形缓冲区调优预设 (msd_lite Hub)'),
			_('共享环形缓冲区让多台设备观看同一频道时仅拉取一路组播流；Wi-Fi 环境下观看 4K 50Mbps 高码率频道推荐使用「4K 高码率防抖预设」。'));
		o.value('4k_stable', _('4K 高码率防抖预设（4 MiB 环形缓冲 + 512 KiB 预热突发，推荐）'));
		o.value('fast_zap', _('极速低延迟切台预设（2 MiB 环形缓冲 + 128 KiB 预热突发）'));
		o.value('custom', _('自定义缓冲区大小'));
		o.default = '4k_stable';

		o = s.taboption('hub', form.Value, 'ring_buffer_kb', _('共享环形缓冲区大小 (KiB)'));
		o.datatype = 'range(256,32768)';
		o.default = '2048';
		o.depends('profile', 'custom');

		o = s.taboption('hub', form.Value, 'precache_kb', _('连接秒开预热帧大小 (Precache KiB)'),
			_('新播放器连入瞬间立即按 188B MPEG-TS 同步字节对齐突发推送历史缓冲数据，加速解码器首帧出画面。'));
		o.datatype = 'range(0,8192)';
		o.default = '512';
		o.depends('profile', 'custom');

		o = s.taboption('hub', form.Value, 'rcvbuf_kb', _('内核 UDP 接收套接字缓冲 (SO_RCVBUF KiB)'));
		o.datatype = 'range(128,16384)';
		o.default = '1024';
		o.depends('profile', 'custom');

		o = s.taboption('hub', form.Value, 'max_clients', _('最大并发播放客户端数'));
		o.datatype = 'range(1,128)';
		o.default = '16';

		o = s.taboption('hub', form.Flag, 'drop_slow_clients', _('自动断开卡死慢速客户端'),
			_('当某台信号极差的无线客户端读取落后超过整圈环形缓冲时主动断开，防止阻塞同频道正常观看的电视。'));
		o.default = '1';

		o = s.taboption('hub', form.Value, 'rejoin_time', _('周期性 IGMP 重加组间隔（秒）'),
			_('填 0 关闭；若上游光猫/交换机不发 IGMP Query 导致看几分钟后断流，可填 120 秒定时刷新成员关系。'));
		o.datatype = 'range(0,3600)';
		o.default = '0';

		o = s.taboption('hub', form.ListValue, 'bind_cpu', _('CPU 核心亲和性绑定'));
		o.value('0', _('自动均衡调度（默认）'));
		o.value('1', _('绑定至 CPU1'));
		o.value('2', _('绑定至 CPU2'));
		o.value('3', _('绑定至 CPU3'));
		o.default = '0';

		o = s.taboption('fcc_rtsp', form.Flag, 'enable_fcc', _('启用运营商 FCC 快速切台引擎'),
			_('兼容电信/联通中兴与华为局端 FCC 协议 (RTCP PT=205 FMT=2/3/4/5)：换台瞬间先向局端拉取 I 帧单播流秒出画面，收到同步通知后无缝平滑切回组播流并去重。'));
		o.default = '1';

		o = s.taboption('fcc_rtsp', form.Value, 'default_fcc', _('全局默认 FCC 服务器（可选）'),
			_('格式 IP:端口（如 10.255.14.1:8027）。若 M3U URL 中已自带 ?fcc=IP:端口 会优先使用 URL 参数，无需在此重复填写。'));
		o.placeholder = '10.x.x.x:8027';
		o.validate = validateHostPortOpt;
		o.depends('enable_fcc', '1');

		o = s.taboption('fcc_rtsp', form.Value, 'fcc_timeout_ms', _('FCC 单播过渡最大时长（毫秒）'));
		o.datatype = 'range(1000,15000)';
		o.default = '4000';
		o.depends('enable_fcc', '1');

		o = s.taboption('fcc_rtsp', form.Flag, 'enable_rtsp', _('启用 RTSP 时移回看转 HTTP 代理 (/rtsp/...)'),
			_('内置异步 RTSP/TCP 交织状态机 (OPTIONS -> DESCRIBE -> SETUP -> PLAY)，自动跟随局端 EPG 302 重定向并剥离 RTP 头输出 HTTP MPEG-TS 流。'));
		o.default = '1';

		o = s.taboption('fcc_rtsp', form.Value, 'rtsp_user_agent', _('RTSP 客户端 User-Agent 标识'));
		o.default = 'Lavf/60.16.100';
		o.depends('enable_rtsp', '1');

		o = s.taboption('fcc_rtsp', form.Value, 'token', _('HTTP 播放鉴权密钥（可选）'),
			_('设置后访问播放与监控路径需附带鉴权参数，防止外网扫端口盗刷带宽。'));
		o.placeholder = _('留空表示局域网免密播放');

		return m;
	},

	render: function(st) {
		var self = this;
		this.statusData = st || {};
		this._tabMaps = {};
		this._tabMounted = {};
		this._tabMapSlots = {
			bridge: E('div', {}),
			omcproxy: E('div', {}),
			msd: E('div', {})
		};

		var initTab = this.activeTab || 'bridge';
		return this.ensureTabMounted(initTab).then(function() {
			self.navEl = E('div', {}, [ self.renderTopNavCards(st) ]);
			self.bridgeStatusEl = E('div', {}, initTab === 'bridge' ? [ self.renderBridgeStatusCard(st) ] : []);
			self.omcStatusEl = E('div', {}, initTab === 'omcproxy' ? [ self.renderOmcStatusCard(st) ] : []);
			self.msdStatusEl = E('div', {}, initTab === 'msd' ? [ self.renderMsdStatusCard(st) ] : []);

			var bridgePanel = E('div', {
				'class': 'ziptv-panel' + (self.activeTab === 'bridge' ? ' is-active' : '')
			}, [
				self.bridgeStatusEl,
				self._tabMapSlots.bridge,
				E('div', { 'class': 'cbi-page-actions ziptv-footer' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-reset',
						'click': function() { self.handleDisableBridge(); }
					}, _('停用专网并归还端口')),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-apply',
						'click': function() {
							self.runMapApply(
								self.bridgeMap, 'zte_iptv', 'apply',
								_('正在应用专网桥连配置'),
								_('正在编排上游 VLAN、网桥端口与独立路由表 108，请稍候...'),
								_('专网桥连配置已成功应用并生效。')
							);
						}
					}, _('应用专网桥连'))
				])
			]);

			var omcPanel = E('div', {
				'class': 'ziptv-panel' + (self.activeTab === 'omcproxy' ? ' is-active' : '')
			}, [
				self.omcStatusEl,
				self._tabMapSlots.omcproxy,
				E('div', { 'class': 'cbi-page-actions ziptv-footer' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-reset',
						'click': function() {
							self.runStopService('zte_omcproxy', 'stop-omc', _('已停用 zte-iptv-omcproxy 组播代理服务。'));
						}
					}, _('停用组播代理')),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-apply',
						'click': function() {
							self.runMapApply(
								self.omcMap, 'zte_omcproxy', 'apply-omc',
								_('正在应用纯 fw4 组播代理'),
								_('正在配置内核 MFC 多播路由与 fw4 nftables 规则，请稍候...'),
								_('zte-iptv-omcproxy 组播代理已成功启动并生效。')
							);
						}
					}, _('启用并应用组播代理'))
				])
			]);

			var msdPanel = E('div', {
				'class': 'ziptv-panel' + (self.activeTab === 'msd' ? ' is-active' : '')
			}, [
				self.msdStatusEl,
				self._tabMapSlots.msd,
				E('div', { 'class': 'cbi-page-actions ziptv-footer' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-reset',
						'click': function() {
							self.runStopService('zte_msd', 'stop-msd', _('已停用 zte-iptv-msd 单播转换服务。'));
						}
					}, _('停用单播转换')),
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-apply',
						'click': function() {
							self.runMapApply(
								self.msdMap, 'zte_msd', 'apply-msd',
								_('正在应用轻量级双擎单播转换'),
								_('正在配置环形缓冲区、FCC/RTSP 引擎并重载 zte-iptv-msd，请稍候...'),
								_('zte-iptv-msd 单播转换服务已成功启动并生效。')
							);
						}
					}, _('启用并应用单播转换'))
				]),
				self.renderM3uConverterCard(st)
			]);

			self.panelEls = {
				bridge: bridgePanel,
				omcproxy: omcPanel,
				msd: msdPanel
			};

			poll.add(function() {
				return self.refreshStatus(true);
			}, 5);

			return E('div', { 'class': 'ziptv-wrap' }, [
				E('div', { 'class': 'ziptv-hero' }, [
					E('div', { 'class': 'ziptv-hero-title' }, _('IPTV 专网中心')),
					E('div', { 'class': 'ziptv-hero-sub' }, _('点击下方三张功能卡片切换「专网桥连」、「纯 fw4 组播代理」与「MSD+FCC 单播转换」'))
				]),
				self.navEl,
				bridgePanel,
				omcPanel,
				msdPanel
			]);
		});
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
