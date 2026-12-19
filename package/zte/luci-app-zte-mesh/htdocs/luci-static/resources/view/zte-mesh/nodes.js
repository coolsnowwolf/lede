'use strict';
'require view';
'require dom';
'require ui';
'require rpc';
'require request';
'require zte-mesh.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return Promise.all([ api.getDashboard(), api.getConfig() ]);
	},

	reloadView: function(container) {
		var self = this;
		return Promise.all([ api.getDashboard(), api.getConfig() ]).then(function(res) {
			dom.content(container, self.renderBody(res, container));
		});
	},

	openSignalPowerModal: function(node, ov, container) {
		var self = this;
		var curOv = ov || {};
		var isTp = (node.proto === 'tplink-easymesh');
		var radios = Array.isArray(node.radios) ? node.radios : [];
		if (!radios.length)
			return;

		var bandControls = {};
		var radioBlocks = radios.map(function(r) {
			var b = (r.subband === '5gh') ? '5gh' : (r.band || '2g');
			var k = 'band_' + b;
			var bandLabel = (b === '5gh') ? '5G 高频' : ((r.subband === '5gl') ? '5G 低频' : (b === '2g' ? '2.4G' : b.toUpperCase()));
			var curLevel = curOv[k + '_power_level'] || (isTp ? (r.power_level || '') : '');
			var curDbm = (!isTp && curOv[k + '_txpower']) ? String(curOv[k + '_txpower']) : '';
			var livePwr = r.txpower_label ? r.txpower_label : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + ' dBm') : '自动');

			var lvSel = E('select', { 'class': 'zmesh-select' }, [
				E('option', { 'value': '', 'selected': !curLevel ? 'selected' : null }, isTp ? '默认（设备原厂高功率）' : '默认（跟随自动）'),
				E('option', { 'value': 'high', 'selected': curLevel === 'high' ? 'selected' : null }, '高（强覆盖）'),
				E('option', { 'value': 'middle', 'selected': curLevel === 'middle' ? 'selected' : null }, '中（均衡覆盖）'),
				E('option', { 'value': 'low', 'selected': curLevel === 'low' ? 'selected' : null }, '低（减小重叠，便于漫游）')
			]);

			var dbmIn = null;
			if (!isTp) {
				dbmIn = E('input', {
					'class': 'zmesh-input',
					'type': 'number',
					'min': '1',
					'max': '30',
					'value': curDbm,
					'placeholder': '可选，填写后优先生效 (1~30 dBm)'
				});
				lvSel.addEventListener('change', function() {
					if (lvSel.value && dbmIn.value)
						dbmIn.value = '';
				});
			}

			bandControls[k] = { lv: lvSel, dbm: dbmIn };
			return E('div', { 'class': 'zmesh-node-card', 'style': 'margin-top:8px;' }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:8px;' }, [
					E('strong', {}, bandLabel + ' 频段'),
					E('span', { 'class': 'zmesh-sub' }, '当前：' + livePwr + (r.channel ? (' · 信道 ' + r.channel) : ''))
				]),
				E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '信号强度档位'), lvSel ]),
				dbmIn ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '自定义功率 (dBm)'), dbmIn ]) : ''
			]);
		});

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var cancelBtn = E('button', { 'type': 'button', 'class': 'btn cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, '取消');
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary',
			'click': function() {
				errEl.style.display = 'none';
				var payload = {
					node_id: node.node_id,
					power_only: true
				};
				Object.keys(bandControls).forEach(function(k) {
					payload[k + '_power_level'] = bandControls[k].lv.value;
					payload[k + '_txpower'] = bandControls[k].dbm ? bandControls[k].dbm.value.trim() : '';
				});
				cancelBtn.setAttribute('disabled', 'disabled');
				saveBtn.setAttribute('disabled', 'disabled');
				saveBtn.classList.add('spinning');
				api.saveNodeOverride(payload).then(function(res) {
					cancelBtn.removeAttribute('disabled');
					saveBtn.removeAttribute('disabled');
					saveBtn.classList.remove('spinning');
					if (res && res.ok === false) {
						errEl.textContent = res.error || '信号强度保存失败';
						errEl.style.display = '';
						return;
					}
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, '信号强度设置已下发'), 3000, 'notice');
					self.reloadView(container);
					window.setTimeout(function() {
						if (container && container.isConnected)
							self.reloadView(container);
					}, 2500);
				}).catch(function(err) {
					cancelBtn.removeAttribute('disabled');
					saveBtn.removeAttribute('disabled');
					saveBtn.classList.remove('spinning');
					errEl.textContent = (err && err.message) ? err.message : '信号强度保存失败';
					errEl.style.display = '';
				});
			}
		}, '应用调节');

		ui.showModal('信号调节 — ' + (node.alias || node.hostname || node.node_id), [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:6px;' },
					'单独调整该节点各频段的信号强度。当跨品牌节点无法统一协同漫游时，可适当调低重叠区域的发射功率以改善终端切换体验。'),
				E('div', {}, radioBlocks),
				E('div', { 'class': 'button-row' }, [
					cancelBtn,
					saveBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-sm');
	},

	openNodeEditor: function(node, ov, container) {
		var self = this;
		var curOv = ov || {};
		var is1905 = (node.proto === 'zte-1905' || node.proto === 'tplink-easymesh' || node.proto === 'easymesh');
		var isTp = (node.proto === 'tplink-easymesh');
		var isExtAp = (node.proto === 'ext-ap');
		var radios = Array.isArray(node.radios) ? node.radios : [];
		var aliasOnly = !!(node.is_fttr_onu || isExtAp || !radios.length);

		var aliasIn = E('input', {
			'class': 'zmesh-input',
			'maxlength': '32',
			'value': curOv.alias || node.custom_alias || '',
			'placeholder': '默认: ' + (node.alias || node.hostname || node.node_id) + '（留空恢复默认）'
		});
		var ssidOvIn = E('input', { 'class': 'zmesh-input', 'value': curOv.ssid_override || '', 'placeholder': '留空则跟随全网统一主 SSID' });
		var bandControls = {};

		var radioBlocks = aliasOnly ? [] : radios.map(function(r) {
			var b = (r.subband === '5gh') ? '5gh' : (r.band || '2g');
			var k = 'band_' + b;
			var bandLabel = (b === '5gh') ? '5G-HIGH (高频)' : ((r.subband === '5gl') ? '5G-LOW (低频)' : b.toUpperCase());
			var disChk = E('input', { 'type': 'checkbox', 'checked': (curOv[k + '_disabled'] === '1' || r.disabled) ? 'checked' : null });

			var curChOv = curOv[k + '_channel'] || '';
			var chOpts = [
				E('option', { 'value': '', 'selected': !curChOv ? 'selected' : null }, '跟随全局 / 保持当前 (' + (r.channel || 'auto') + ')')
			];
			var seenCh = {};
			(r.supported_channels || [ 'auto' ]).forEach(function(ch) {
				var cs = String(ch);
				if (seenCh[cs])
					return;
				seenCh[cs] = true;
				chOpts.push(E('option', { 'value': cs, 'selected': String(curChOv) === cs ? 'selected' : null },
					cs === 'auto' ? '自动优选 (Auto)' : ('信道 ' + cs)));
			});
			var chSel = E('select', { 'class': 'zmesh-select' }, chOpts);

			var curHtOv = curOv[k + '_htmode'] || '';
			var htOpts = [
				E('option', { 'value': '', 'selected': !curHtOv ? 'selected' : null }, '跟随全局 / 保持当前 (' + (r.htmode || 'HE80') + ')')
			];
			(r.supported_htmodes || [ r.htmode ]).forEach(function(ht) {
				if (!ht)
					return;
				htOpts.push(E('option', { 'value': ht, 'selected': curHtOv === ht ? 'selected' : null },
					ht === 'auto' ? '自动频宽 (Auto)' : ht));
			});
			var htSel = E('select', { 'class': 'zmesh-select' }, htOpts);

			var pwrDefTxt = r.txpower_label ? r.txpower_label : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + ' dBm') : '自动功率');
			var curLv = curOv[k + '_power_level'] || (isTp ? (r.power_level || '') : '');
			var pwrLvSel = isTp ? E('select', { 'class': 'zmesh-select' }, [
				E('option', { 'value': '', 'selected': !curLv ? 'selected' : null }, '默认 (' + pwrDefTxt + ')'),
				E('option', { 'value': 'high', 'selected': curLv === 'high' ? 'selected' : null }, '高（强覆盖）'),
				E('option', { 'value': 'middle', 'selected': curLv === 'middle' ? 'selected' : null }, '中（均衡）'),
				E('option', { 'value': 'low', 'selected': curLv === 'low' ? 'selected' : null }, '低（减小重叠）')
			]) : null;
			var pwrIn = !isTp ? E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '1', 'max': '30', 'value': curOv[k + '_txpower'] ? String(curOv[k + '_txpower']) : '', 'placeholder': '留空保持默认 (' + pwrDefTxt + ')' }) : null;
			var biIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '40', 'max': '1000', 'value': curOv[k + '_beacon_int'] ? String(curOv[k + '_beacon_int']) : '', 'placeholder': '留空跟随全局 (默认 100 ms)' });

			bandControls[k] = { dis: disChk, ch: chSel, ht: htSel, pwr: pwrIn, lv: pwrLvSel, bi: biIn };
			return E('div', { 'class': 'zmesh-node-card', 'style': 'margin-top:8px;' }, [
				E('strong', {}, bandLabel + ' 频段'),
				!is1905 ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '关闭该频段'), disChk ]) : '',
				E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '信道设置'), chSel ]),
				(!is1905 || isTp || node.proto === 'zte-1905') ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '频宽模式'), htSel ]) : '',
				isTp
					? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '信号强度'), pwrLvSel ])
					: E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '发射功率 (1~30 dBm)'), pwrIn ]),
				!is1905 ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, 'Beacon 间隔 (40~1000 ms)'), biIn ]) : ''
			]);
		});

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var saveModalBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary',
			'click': function() {
				errEl.style.display = 'none';
				var payload = {
					node_id: node.node_id,
					alias: aliasIn.value,
					fttr_sn: node.fttr_sn || '',
					alias_only: aliasOnly
				};
				if (!aliasOnly) {
					payload.ssid_override = ssidOvIn.value;
					Object.keys(bandControls).forEach(function(k) {
						payload[k + '_disabled'] = bandControls[k].dis.checked;
						payload[k + '_channel'] = bandControls[k].ch.value;
						payload[k + '_htmode'] = bandControls[k].ht.value;
						if (bandControls[k].lv) {
							payload[k + '_power_level'] = bandControls[k].lv.value;
							payload[k + '_txpower'] = '';
						} else if (bandControls[k].pwr) {
							payload[k + '_txpower'] = bandControls[k].pwr.value.trim();
						}
						payload[k + '_beacon_int'] = bandControls[k].bi.value.trim();
					});
				}
				saveModalBtn.setAttribute('disabled', 'disabled');
				api.saveNodeOverride(payload).then(function(res) {
					saveModalBtn.removeAttribute('disabled');
					if (res && res.ok === false) {
						errEl.textContent = res.error || '保存节点配置失败';
						errEl.style.display = '';
						return;
					}
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, aliasOnly ? '节点房间别名已保存' : '节点配置已保存并同步生效'), 3000, 'notice');
					self.reloadView(container);
				}).catch(function(err) {
					saveModalBtn.removeAttribute('disabled');
					errEl.textContent = (err && err.message) ? err.message : '保存节点配置失败';
					errEl.style.display = '';
				});
			}
		}, aliasOnly ? '保存别名' : '保存并下发');

		var modalTitle = node.is_fttr_onu ? '修改从光猫备注名称 — ' :
			(isExtAp ? '修改节点备注名称 — ' : '节点设置 — ');

		ui.showModal(modalTitle + (node.alias || node.hostname || node.node_id), [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, node.is_fttr_onu ? '位置备注 (同步至 FTTR)' : '节点名称 / 位置备注'),
						aliasIn
					]),
					(!node.is_fttr_onu && !is1905 && !isExtAp) ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '独立 SSID（留空跟随主网）'),
						ssidOvIn
					]) : ''
				]),
				isExtAp ? E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' },
					'提示：该节点以第三方有线 AP 方式接入，请在设备原厂管理页面设置与主路由相同的 Wi-Fi 名称和密码以实现漫游切换。') : '',
				E('div', {}, radioBlocks),
				E('div', { 'class': 'button-row' }, [
					E('button', { 'type': 'button', 'class': 'btn cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, '取消'),
					saveModalBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-md');
	},

	openUpgradeModal: function(node, container) {
		var self = this;
		var isTp = (node.proto === 'tplink-easymesh' || node.vendor === 'TP-Link');
		var isLocal = (node.role === 'master' || node.role === 'controller');
		var dispName = node.alias || node.hostname || node.node_id;
		var pollTimer = null;
		var busy = false;

		var stopPoll = function() {
			if (pollTimer) {
				window.clearInterval(pollTimer);
				pollTimer = null;
			}
		};

		var fileIn = E('input', {
			'type': 'file',
			'accept': '.bin,.itb,.img,.trx,.gz',
			'style': 'width:100%;'
		});
		var fileMetaEl = E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:4px;' },
			isTp ? '请选择对应型号的 TP-Link 原厂升级固件 (.bin)' : '请选择适用于该设备的 ZWRT / OpenWrt sysupgrade 固件包 (.bin / .itb)');

		fileIn.addEventListener('change', function() {
			var f = fileIn.files && fileIn.files[0];
			if (!f) {
				fileMetaEl.textContent = '未选择固件文件';
				return;
			}
			var mb = (f.size / (1024 * 1024)).toFixed(2);
			fileMetaEl.textContent = '已选择：' + f.name + ' (' + mb + ' MB)';
		});

		var pwdIn = isTp ? E('input', {
			'class': 'zmesh-input',
			'type': 'password',
			'autocomplete': 'off',
			'placeholder': '留空自动认证（若节点曾独立设置过管理密码请在此填写）'
		}) : null;

		var keepChk = !isTp ? E('input', { 'type': 'checkbox', 'checked': 'checked' }) : null;

		var progWrap = E('div', { 'style': 'display:none;margin-top:10px;' });
		var progText = E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:5px;' }, '准备中...');
		var progFill = E('div', {
			'style': 'height:8px;width:0%;border-radius:999px;background:var(--primary-color-high,#2563eb);transition:width .25s ease;'
		});
		var progBar = E('div', {
			'style': 'height:8px;width:100%;border-radius:999px;background:rgba(148,163,184,0.28);overflow:hidden;'
		}, [ progFill ]);
		progWrap.appendChild(progText);
		progWrap.appendChild(progBar);

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-top:10px;' });
		var okEl = E('div', { 'class': 'alert-message notice', 'style': 'display:none;margin-top:10px;' });

		var closeBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn',
			'click': function() {
				stopPoll();
				ui.hideModal();
			}
		}, '关闭');

		var startBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary'
		}, '上传并升级');

		var setBusy = function(flag) {
			busy = flag;
			fileIn.disabled = flag;
			if (pwdIn) pwdIn.disabled = flag;
			if (keepChk) keepChk.disabled = flag;
			startBtn.disabled = flag;
			startBtn.classList.toggle('spinning', flag);
		};

		var showErr = function(msg) {
			okEl.style.display = 'none';
			errEl.textContent = msg || '固件升级失败';
			errEl.style.display = '';
		};

		var beginPollStatus = function() {
			stopPoll();
			pollTimer = window.setInterval(function() {
				api.upgradeStatus().then(function(st) {
					if (!st)
						return;
					if (st.node_id && String(st.node_id).toLowerCase() !== String(node.node_id).toLowerCase())
						return;
					var p = Math.max(0, Math.min(100, Number(st.progress || 0)));
					var uiPct = 50 + Math.round(p * 0.5);
					progFill.style.width = uiPct + '%';
					if (st.message)
						progText.textContent = st.message + ' (' + uiPct + '%)';
					if (!st.active) {
						stopPoll();
						setBusy(false);
						if (st.ok) {
							progFill.style.width = '100%';
							okEl.textContent = st.message || '固件已写入，节点正在重启，请勿断电。';
							okEl.style.display = '';
							errEl.style.display = 'none';
							self.reloadView(container);
						} else {
							showErr(st.error || '节点固件升级失败');
						}
					}
				}).catch(function() {});
			}, 1200);
		};

		startBtn.addEventListener('click', function() {
			if (busy)
				return;
			errEl.style.display = 'none';
			okEl.style.display = 'none';
			var file = fileIn.files && fileIn.files[0];
			if (!file) {
				showErr('请先选择要上传的固件文件');
				return;
			}
			if (file.size < 65536 || file.size > 100663296) {
				showErr('固件文件大小异常（需在 64 KB ~ 96 MB 之间）');
				return;
			}

			setBusy(true);
			progWrap.style.display = '';
			progFill.style.width = '2%';
			progText.textContent = '正在上传固件到主路由... (0%)';

			var fd = new FormData();
			fd.append('sessionid', rpc.getSessionID());
			fd.append('filename', '/tmp/zte_mesh_fw_upload.bin');
			fd.append('filedata', file);

			request.post(L.env.cgi_base + '/cgi-upload', fd, {
				timeout: 0,
				progress: function(pev) {
					if (pev && pev.total > 0) {
						var upPct = Math.min(50, Math.round((pev.loaded / pev.total) * 50));
						progFill.style.width = upPct + '%';
						progText.textContent = '正在上传固件到主路由... (' + upPct + '%)';
					}
				}
			}).then(function(res) {
				var reply = null;
				try { reply = res.json(); } catch (e) { reply = null; }
				if (!res || !res.ok || (reply && reply.failure)) {
					throw new Error((reply && reply.message) ? ('上传失败: ' + reply.message) : '固件上传请求失败');
				}
				progFill.style.width = '52%';
				progText.textContent = '上传完成，正在触发节点固件校验与升级...';
				return api.nodeUpgrade({
					node_id: node.node_id,
					keep_cfg: keepChk ? !!keepChk.checked : true,
					password: pwdIn ? pwdIn.value : ''
				});
			}).then(function(r) {
				if (!r || r.ok === false) {
					setBusy(false);
					showErr((r && r.error) || '节点拒绝执行固件升级');
					return;
				}
				if (r.active) {
					beginPollStatus();
				} else {
					setBusy(false);
					progFill.style.width = '100%';
					progText.textContent = r.message || '升级指令已下发 (100%)';
					okEl.textContent = r.message || '固件校验通过，节点正在写入并重启，请勿断电。';
					okEl.style.display = '';
					self.reloadView(container);
				}
			}).catch(function(e) {
				stopPoll();
				setBusy(false);
				showErr((e && e.message) ? e.message : '固件上传或升级通信失败');
			});
		});

		ui.showModal('节点固件升级 — ' + dispName, [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-card', 'style': 'margin-bottom:10px;' }, [
					E('div', { 'class': 'zmesh-sub' }, '目标节点：' + dispName + ' (' + (node.oem_name || node.model || '-') + ')'),
					E('div', { 'class': 'zmesh-sub' }, '当前固件：' + (node.fw_ver || '-') + '  ·  IP：' + (node.ip || '-')),
					E('div', { 'class': 'zmesh-sub' }, '升级方式：' + (isTp ? 'TP-Link EasyMesh 本地 HTTP 刷机通道' : (isLocal ? '本机 ZWRT Sysupgrade' : 'ZWRT 子节点远程 Sysupgrade')))
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '选择固件文件'),
						fileIn
					]),
					fileMetaEl,
					isTp ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '节点管理密码'),
						pwdIn
					]) : E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '保留当前配置'),
						keepChk
					])
				]),
				progWrap,
				errEl,
				okEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, '警告：刷写期间严禁切断节点或主路由电源，节点重启上线约需 1~3 分钟。'),
				E('div', { 'class': 'button-row' }, [
					closeBtn,
					startBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-sm');
	},

	sendNodeCmd: function(node, cmd, label, container) {
		var self = this;
		return api.meshAction({
			cmd: cmd,
			node_id: node ? node.node_id : '',
			onu_id: (node && node.fttr_onu_id !== undefined) ? node.fttr_onu_id : -1,
			olt_node_id: (node && node.fttr_olt_node_id) ? node.fttr_olt_node_id : ''
		}).then(function(r) {
			if (r && r.ok === false) {
				ui.addTimeLimitedNotification(null, E('p', {}, r.error || (label + '失败')), 4000, 'danger');
				return r;
			}
			ui.addTimeLimitedNotification(null, E('p', {}, '已执行：' + label), 2500, 'notice');
			self.reloadView(container);
			return r;
		});
	},

	renderBody: function(res, container) {
		var self = this;
		var dash = res[0] || {};
		var cfg = res[1] || {};
		var overrides = cfg.overrides || {};
		var nodes = dash.nodes || [];

		var cards = nodes.map(function(n) {
			var isLocal = n.node_id === dash.local_node_id;
			var nidKey = String(n.node_id || '').toLowerCase();
			var dispName = (overrides[nidKey] && overrides[nidKey].alias) || n.alias || n.hostname || n.node_id;
			var isOem = api.isOemStockProto(n.proto);
			var isTpEasyMesh = (n.proto === 'tplink-easymesh' || n.proto === 'easymesh');
			var isExtAp = (n.proto === 'ext-ap');
			var nodeAdminUrl = (!isLocal && !n.is_fttr_onu) ? api.formatHostUrl(n.ip, isOem ? '/' : '/cgi-bin/luci/') : '';

			var isOnline = isLocal || (n.online !== false && !n.blocked);
			var bhTone = !isOnline ? 'muted' : ((n.backhaul_type === 'fttr') ? 'cyan' : (n.backhaul_type === 'wired' ? 'ok' : 'purple'));
			var badges = [
				isLocal ? api.pill('accent', api.roleLabel(n.role)) : api.pill(bhTone, api.backhaulLabel(n.backhaul_type)),
				api.pill('muted', api.protoTag(n))
			];

			if (n.fttr_merged && n.optical_health)
				badges.push(api.pill(n.optical_health.level, n.optical_health.label));

			if (n.is_fttr_onu && n.optical_health) {
				badges.push(api.pill(n.optical_health.level, n.optical_health.label));
			} else if (n.need_re_pair) {
				badges.push(api.pill('warn', '需重新配对同步'));
			} else {
				var txTone = n.blocked ? 'err' : (!isOnline ? 'muted' : (n.tx_status === 'rolled_back' ? 'warn' : (n.tx_status === 'discovered' ? 'warn' : 'ok')));
				var txText = n.blocked ? '已隔离' : (!isOnline ? '离线' : (n.tx_status === 'rolled_back' ? '配置已回滚' : (n.tx_status === 'applying' ? '同步中...' : (n.tx_status === 'discovered' ? '已发现 / 待同步' : '已同步'))));
				badges.push(api.pill(txTone, txText));
			}

			var detailLine = '';
			if (n.is_fttr_onu) {
				var uniStr = (n.fttr_unis || []).map(function(u) {
					return 'UNI' + u.port + ':' + (u.link ? ((u.speed_mbps || 1000) + 'M') : '未连');
				}).join(' | ');
				var hasTx = (n.onu_tx_dbm != null && isFinite(Number(n.onu_tx_dbm)) && Number(n.onu_tx_dbm) > -39.5);
				var hasOltRx = (n.olt_rx_dbm != null && isFinite(Number(n.olt_rx_dbm)) && Number(n.olt_rx_dbm) > -39.5);
				detailLine = '光距: ' + (n.distance_m != null && isFinite(Number(n.distance_m)) ? (Number(n.distance_m).toFixed(1) + ' m') : '-') +
					(hasTx ? (' · 从光猫发光: ' + Number(n.onu_tx_dbm).toFixed(1) + ' dBm') :
						(hasOltRx ? (' · OLT回光: ' + Number(n.olt_rx_dbm).toFixed(1) + ' dBm') : '')) +
					(uniStr ? (' · ' + uniStr) : '');
			} else if (n.role === 'master') {
				detailLine = '有线主路由模式（本机无线不参与 Mesh 广播）';
			} else if (isExtAp && (!n.radios || !n.radios.length)) {
				detailLine = '第三方有线 AP' +
					(n.backhaul_port ? ('（' + (n.link_port_shared ? '经 ' : '上联 ') + String(n.backhaul_port).toUpperCase() + (n.link_port_shared ? ' 共享口' : '') + '）') : '');
			} else {
				detailLine = (n.radios || []).map(function(r) {
					var bTag = (r.subband === '5gh') ? '5G-H' : ((r.subband === '5gl') ? '5G-L' : String(r.band || '2g').toUpperCase());
					var utilStr = (r.chan_util_pct && Number(r.chan_util_pct) > 0) ? (' · 负载 ' + r.chan_util_pct + '%') : '';
					var pwrStr = r.txpower_label ? r.txpower_label : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + 'dBm') : '自动功率');
					return bTag + ': ' + (r.disabled ? '已关闭' : ('CH ' + r.channel + ' · ' + r.htmode + ' · ' + pwrStr + utilStr));
				}).join('  |  ') || '等待节点上报无线射频能力...';
			}

			var fttrMetaLine = '';
			if (n.fttr_merged) {
				var mRx = (n.onu_rx_dbm != null && isFinite(Number(n.onu_rx_dbm)) && Number(n.onu_rx_dbm) > -39.5) ? (Number(n.onu_rx_dbm).toFixed(1) + ' dBm') : '-';
				var mTx = (n.onu_tx_dbm != null && isFinite(Number(n.onu_tx_dbm)) && Number(n.onu_tx_dbm) > -39.5) ? (Number(n.onu_tx_dbm).toFixed(1) + ' dBm') : '';
				var mDist = (n.distance_m != null && isFinite(Number(n.distance_m))) ? (Number(n.distance_m).toFixed(1) + ' m') : '-';
				fttrMetaLine = 'FTTR 光回程 · SN: ' + (n.fttr_sn || '-') + ' · 收光 ' + mRx + (mTx ? (' / 发光 ' + mTx) : '') + ' · 光距 ' + mDist;
			}

			var caps = n.capabilities || {};
			var canLed = (caps.led !== undefined) ? !!caps.led : (!n.is_fttr_onu && !isExtAp && !isTpEasyMesh);
			var canLocate = (caps.locate !== undefined) ? !!caps.locate : (!n.is_fttr_onu && !isOem);
			var canReboot = (caps.reboot !== undefined) ? !!caps.reboot : (!isExtAp && n.proto !== 'easymesh');
			var ledStatus = (!n.is_fttr_onu && (n.light_state === 1 || n.light_state === 0 || n.led_state === 'on' || n.led_state === 'off')) ?
				(' · 面板灯: ' + ((n.light_state === 1 || n.led_state === 'on') ? '常亮' : '已关')) : '';
			var fwStatus = n.fw_ver ? (' · 固件: ' + n.fw_ver) : '';
			var portStrip = api.renderPortStrip(n.ports);

			var actions = [];
			if (n.is_fttr_onu) {
				actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary', 'click': function() { self.openNodeEditor(n, overrides[nidKey], container); } }, '修改房间别名'));
				actions.push(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.confirmModal('重启 FTTR 从光猫', '确认通过 OMCI 重启 FTTR 从光猫 [' + dispName + ']？', '确认重启', function() {
							return self.sendNodeCmd(n, 'reboot_onu', '重启从光猫 ' + dispName, container);
						});
					}
				}, '重启从光猫'));
				actions.push(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm' + (n.blocked ? '' : ' zmesh-btn-danger'),
					'click': function() {
						var cmd = n.blocked ? 'unisolate_onu' : 'isolate_onu';
						var actName = n.blocked ? '恢复从光猫光路' : '隔离从光猫光路';
						if (!n.blocked) {
							api.confirmModal('隔离从光猫光路', '确认隔离从光猫 [' + dispName + '] 的下行光路？', '确认隔离', function() {
								return self.sendNodeCmd(n, cmd, actName + ' ' + dispName, container);
							});
							return;
						}
						self.sendNodeCmd(n, cmd, actName + ' ' + dispName, container);
					}
				}, n.blocked ? '恢复光路' : '光路隔离'));
				actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': L.url('admin/network/zte-fttr') }, '光路详情'));
				actions.push(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
					'click': function() {
						var isOn = (n.online !== false);
						var tip = '确认删除 FTTR 从光猫 [' + dispName + '] 的别名与登记记录？' +
							(isOn ? '\n提示：该从光猫当前在线，若光纤未拔出将会被 OLT 自动重新发现。' : '');
						api.confirmModal('删除 FTTR 从光猫记录', tip, '删除节点', function() {
							return self.sendNodeCmd(n, 'remove_node', '删除从光猫 ' + dispName, container);
						});
					}
				}, '删除节点'));
			} else if (isExtAp) {
				actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary', 'click': function() { self.openNodeEditor(n, overrides[nidKey], container); } }, '修改备注'));
				if (nodeAdminUrl)
					actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': nodeAdminUrl, 'target': '_blank', 'rel': 'noopener' }, '打开后台'));
				if (!isLocal) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal('移除节点', '确认移除第三方 AP 节点 [' + dispName + ']？移除后可在网络拓扑页重新添加。', '删除节点', function() {
								return self.sendNodeCmd(n, 'remove_node', '删除节点 ' + dispName, container);
							});
						}
					}, '删除节点'));
				}
			} else {
				actions.push(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
					'click': function() { self.openNodeEditor(n, overrides[nidKey], container); }
				}, '节点设置'));
				if (n.role !== 'master' && Array.isArray(n.radios) && n.radios.length > 0) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openSignalPowerModal(n, overrides[nidKey], container); }
					}, '信号调节'));
				}
				if (canLed) {
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'led_on', '开启面板指示灯 (' + dispName + ')', container); } }, '开灯'));
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'led_off', '关闭面板指示灯 (' + dispName + ')', container); } }, '关灯'));
				}
				if (canLocate)
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'locate', '面板灯闪烁定位 (' + dispName + ')', container); } }, '闪灯定位'));
				if (isTpEasyMesh && n.vendor === 'TP-Link')
					actions.push(E('span', { 'class': 'zmesh-pill zmesh-pill-muted', 'title': '该型号入网后原厂固件默认关闭独立 Web 管理页面，参数由主路由统一下发' }, '独立后台不可访问'));
				else if (nodeAdminUrl)
					actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': nodeAdminUrl, 'target': '_blank', 'rel': 'noopener' }, '打开后台'));
				if (n.fttr_merged)
					actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': L.url('admin/network/zte-fttr') }, '光路详情'));
				if (caps.firmware_upgrade && n.online !== false) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openUpgradeModal(n, container); }
					}, '固件升级'));
				}
				if (!isLocal && canReboot) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal('重启节点', '确认远程重启节点 [' + dispName + ']？重启期间该节点下挂终端将短暂断开。', '重启节点', function() {
								return self.sendNodeCmd(n, 'reboot', '重启节点 ' + dispName, container);
							});
						}
					}, '重启节点'));
				}
				if (!isLocal) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							var isOn = (n.online !== false);
							var tip = isOn ?
								('确认删除节点 [' + dispName + '] 及其配网与射频设置记录？') :
								('确认删除离线节点 [' + dispName + '] 的配置记录？');
							api.confirmModal('删除节点', tip, '删除节点', function() {
								return self.sendNodeCmd(n, 'remove_node', '删除节点 ' + dispName, container);
							});
						}
					}, '删除节点'));
				}
			}

			var dotCls = 'zmesh-status-dot ' + (n.blocked ? 'is-err' : (isOnline ? 'is-online' : 'is-offline'));
			return E('div', { 'class': 'zmesh-node-card' + (isOnline ? '' : ' is-offline') }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;' }, [
					E('div', { 'style': 'display:flex;align-items:center;gap:7px;min-width:0;' }, [
						E('span', { 'class': dotCls, 'title': n.blocked ? '光路已隔离' : (isOnline ? '在线' : '离线') }),
						E('strong', { 'style': 'font-size:14.5px;' }, dispName)
					]),
					E('div', { 'style': 'display:flex;gap:5px;flex-wrap:wrap;' }, badges)
				]),
				E('div', { 'class': 'zmesh-sub' },
					'型号: ' + (n.oem_name || n.model || '-') +
					' · 地址: ' + (n.is_fttr_onu ? ('SN ' + (n.fttr_sn || '-')) : (n.ip || '-')) +
					(n.fttr_parent_sn ? (' · 上联从光猫: ' + n.fttr_parent_sn) : '') +
					fwStatus +
					ledStatus),
				portStrip,
				fttrMetaLine ? E('div', { 'class': 'zmesh-sub', 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, fttrMetaLine) : '',
				E('div', { 'style': 'font-size:12.2px;font-family:var(--zmesh-mono);' }, detailLine),
				E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;margin-top:4px;' }, actions)
			]);
		});

		var isEnabled = !!dash.enabled;
		var isAgentRole = (dash.role === 'agent');
		var hasAnyLedCap = nodes.some(function(n) {
			return !n.is_fttr_onu && n.online !== false && n.capabilities && n.capabilities.led;
		});
		return E('div', { 'class': 'zmesh-root' }, [
			!isEnabled ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, 'Mesh 插件当前处于关闭状态（后台进程已停止）。如需管理节点，请前往「无线与组网」勾选「启用 Mesh」总开关并保存。'),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zte-mesh/quick') }, '前往开启 Mesh')
			]) : '',
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '节点管理'),
						E('div', { 'class': 'zmesh-sub' }, '管理主路由及已接入的 Mesh 子节点，支持网口状态查看、独立信号调节、面板指示灯控制与远程重启')
					]),
					(isEnabled && !isAgentRole && hasAnyLedCap) ? E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;' }, [
						E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(null, 'all_leds_on', '全部节点开灯', container); } }, '全部开灯'),
						E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(null, 'all_leds_off', '全部节点关灯', container); } }, '全部关灯')
					]) : ''
				]),
				!isEnabled ? E('div', { 'class': 'zmesh-sub', 'style': 'padding:8px 0;' }, 'Mesh 服务未启动，暂无节点信息。') :
					(cards.length ? E('div', { 'class': 'zmesh-node-grid' }, cards) :
						E('div', { 'class': 'zmesh-sub', 'style': 'padding:8px 0;' }, '正在等待节点状态上报，请稍后刷新。'))
			])
		]);
	},

	render: function(res) {
		var container = E('div');
		dom.content(container, this.renderBody(res, container));
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
