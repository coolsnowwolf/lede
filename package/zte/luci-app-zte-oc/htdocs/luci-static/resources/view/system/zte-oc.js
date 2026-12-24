'use strict';
'require view';
'require rpc';
'require ui';
'require poll';

var callStatus = rpc.declare({
	object: 'luci.zte-oc',
	method: 'status',
	expect: {}
});

var callTestApply = rpc.declare({
	object: 'luci.zte-oc',
	method: 'test_apply',
	params: [ 'npu_freq', 'cci_mode', 'nppt_freq', 'enabled', 'boot_delay' ],
	expect: {}
});

var callConfirm = rpc.declare({
	object: 'luci.zte-oc',
	method: 'confirm',
	params: [ 'npu_freq', 'cci_mode', 'nppt_freq', 'enabled', 'boot_delay' ],
	expect: {}
});

var callRollback = rpc.declare({
	object: 'luci.zte-oc',
	method: 'rollback',
	params: [ 'to_stock' ],
	expect: {}
});

var NPU_CHOICES = [
	{ val: 688,  label: '688 MHz (原厂默认 · SE/TM 344 MHz)' },
	{ val: 750,  label: '750 MHz (+9% · SE/TM 375 MHz)' },
	{ val: 800,  label: '800 MHz (+16% · 联超 CCI 800M 甜点 · SE/TM 400 MHz)' },
	{ val: 900,  label: '900 MHz (+31% · SE/TM 450 MHz)' },
	{ val: 1000, label: '1000 MHz (+45% · 追平 132 原厂高余量 · SE/TM 500 MHz)' },
	{ val: 1100, label: '1100 MHz (+60% · 可配 CCI 550M · SE/TM 550 MHz)' },
	{ val: 1200, label: '1200 MHz (+74% · 实测最强可配 CCI 600M · SE/TM 600 MHz)' }
];

var NPPT_CHOICES = [
	{ val: 416, label: '416 MHz (原厂默认 · pll_fpp/6)' },
	{ val: 500, label: '500 MHz (推荐 Wi-Fi WOE / PON USCH · 内置 clk500m)' },
	{ val: 625, label: '625 MHz (+50% · pll_fpp/4)' }
];

function fmtMhz(khz) {
	if (khz == null || isNaN(khz))
		return '--';
	return (Number(khz) / 1000).toFixed(1) + ' MHz';
}

function fmtTemp(mc) {
	if (mc == null || isNaN(mc))
		return '--';
	return (Number(mc) / 1000).toFixed(1) + ' °C';
}

function fmtMv(uv) {
	if (uv == null || isNaN(uv))
		return '--';
	return (Number(uv) / 1000).toFixed(0) + ' mV';
}

function buildCciOptions(npuMhz) {
	var opts = [];
	var autoMhz = (npuMhz <= 800) ? npuMhz : ((npuMhz >= 1100) ? Math.floor(npuMhz / 2) : 500);
	opts.push({
		val: 'auto',
		label: _('Auto optimal safe') + ' (' + autoMhz + ' MHz)'
	});
	opts.push({
		val: '500',
		label: '500 MHz (' + _('Factory independent mux 7') + ')'
	});
	opts.push({
		val: '400',
		label: '400 MHz (' + _('Low-power independent mux 5') + ')'
	});
	if (npuMhz <= 800) {
		opts.push({
			val: 'sync',
			label: npuMhz + ' MHz (' + _('Sync with NPU, mux 6') + ')'
		});
	}
	if (npuMhz >= 1000) {
		opts.push({
			val: 'half',
			label: Math.floor(npuMhz / 2) + ' MHz (' + _('Half NPU, mux 4') + ')'
		});
	}
	return opts;
}

return view.extend({
	load: function() {
		return callStatus();
	},

	render: function(initialData) {
		var self = this;
		var state = initialData || {};
		var modalOpen = false;
		var confirmTimer = null;

		var css = E('style', {}, [
			'.zte-oc-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(175px, 1fr)); gap: 10px; margin: 12px 0 18px; }',
			'.zte-oc-card { border: 1px solid rgba(128,128,128,0.25); border-radius: 6px; padding: 10px 12px; background: rgba(128,128,128,0.05); }',
			'.zte-oc-card-k { font-size: 12px; opacity: 0.72; margin-bottom: 4px; }',
			'.zte-oc-card-v { font-size: 18px; font-weight: 600; line-height: 1.25; }',
			'.zte-oc-card-sub { font-size: 11px; opacity: 0.68; margin-top: 3px; }',
			'.zte-oc-banner { padding: 10px 12px; border-radius: 6px; margin: 8px 0 14px; font-size: 13px; display: none; }',
			'.zte-oc-banner.info { display: block; border: 1px solid rgba(33,150,243,0.4); background: rgba(33,150,243,0.08); }',
			'.zte-oc-banner.err { display: block; border: 1px solid rgba(244,67,54,0.5); background: rgba(244,67,54,0.10); }',
			'.zte-oc-banner.ok { display: block; border: 1px solid rgba(76,175,80,0.45); background: rgba(76,175,80,0.09); }',
			'.zte-oc-note { font-size: 12px; opacity: 0.78; margin-top: 10px; line-height: 1.55; }',
			'.zte-oc-actions { display: flex; flex-wrap: wrap; gap: 10px; margin-top: 16px; }'
		].join('\n'));

		var bannerEl = E('div', { 'class': 'zte-oc-banner' });
		function setBanner(kind, msg) {
			if (!msg) {
				bannerEl.className = 'zte-oc-banner';
				bannerEl.textContent = '';
				return;
			}
			bannerEl.className = 'zte-oc-banner ' + kind;
			bannerEl.textContent = msg;
		}

		/* Live telemetry card value nodes */
		var elPpu = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elPpuSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');
		var elSe = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elSeSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');
		var elCci = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elCciSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');
		var elNppt = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elNpptSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');
		var elCalib = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elCalibSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');
		var elTemp = E('div', { 'class': 'zte-oc-card-v' }, '--');
		var elTempSub = E('div', { 'class': 'zte-oc-card-sub' }, '--');

		var cardsGrid = E('div', { 'class': 'zte-oc-grid' }, [
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('NPU PPU (1x)')),
				elPpu, elPpuSub
			]),
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('SE / PLCR / Eth TM (1/2)')),
				elSe, elSeSub
			]),
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('CCI Coherent Bus')),
				elCci, elCciSub
			]),
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('NPPT / WOE1 / PON USCH')),
				elNppt, elNpptSub
			]),
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('SQM / PLCR Calibration')),
				elCalib, elCalibSub
			]),
			E('div', { 'class': 'zte-oc-card' }, [
				E('div', { 'class': 'zte-oc-card-k' }, _('SoC PVT Temp / CPU')),
				elTemp, elTempSub
			])
		]);

		function updateTelemetry(d) {
			if (!d || !d.live)
				return;
			var l = d.live;
			elPpu.textContent = fmtMhz(l.ppu_khz);
			elPpuSub.textContent = 'pll_1376m VCO ' + fmtMhz(l.vco_khz);

			elSe.textContent = fmtMhz(l.se_khz);
			elSeSub.textContent = 'PVT (1/4) ' + fmtMhz(l.pvt_khz);

			elCci.textContent = fmtMhz(l.cci_khz);
			elCciSub.textContent = 'mux=' + (l.cci_mux != null ? l.cci_mux : '--') +
				' (' + (d.live_cci_mode || '--') + ', <= 800 MHz)';

			elNppt.textContent = fmtMhz(l.nppt_khz);
			elNpptSub.textContent = 'mux=' + (l.nppt_mux != null ? l.nppt_mux : '--') +
				' div=' + (l.nppt_div != null ? l.nppt_div : '--');

			elCalib.textContent = (l.police_bps || '--') + ' bps/tok';
			var pct = l.ssch_permille ? (l.ssch_permille / 10).toFixed(1) + '%' : '--';
			elCalibSub.textContent = 'SSCH ' + pct +
				(d.qos && d.qos.enabled ? ' · SQM ON' : ' · SQM OFF');

			elTemp.textContent = fmtTemp(d.temp_mc);
			var c = d.cpu || {};
			elTempSub.textContent = 'CPU ' + fmtMhz(c.cur_khz) + ' · ' + fmtMv(c.voltage_uv) + ' (max 881 mV)';
		}

		updateTelemetry(state);

		if (!state.supported) {
			return E('div', { 'class': 'cbi-map' }, [
				css,
				E('h2', {}, _('ZTE ZX279133 NPU / CCI Frequency')),
				E('div', { 'class': 'alert-message warning' },
					_('Kernel OC sysfs interface (/sys/bus/platform/devices/10e10000.clock-controller/oc_status) is not present on this device or SoC.'))
			]);
		}

		/* Form controls */
		var cfg = state.config || {};
		var initNpu = state.live_npu_mhz || cfg.npu_freq || 688;
		var initCci = cfg.cci_mode || state.live_cci_mode || 'auto';
		var initNppt = state.live_nppt_mhz || cfg.nppt_freq || 416;

		var npuSelect = E('select', { 'class': 'cbi-input-select', 'id': 'zte-oc-npu' },
			NPU_CHOICES.map(function(c) {
				var opt = E('option', { 'value': String(c.val) }, c.label);
				if (c.val === initNpu) opt.selected = true;
				return opt;
			}));

		var cciSelect = E('select', { 'class': 'cbi-input-select', 'id': 'zte-oc-cci' });

		function rebuildCciSelect(npuVal, wantedVal) {
			var opts = buildCciOptions(npuVal);
			var found = false;
			Array.from(cciSelect.childNodes).forEach(function(n) {
				cciSelect.removeChild(n);
			});
			opts.forEach(function(o) {
				var el = E('option', { 'value': o.val }, o.label);
				if (o.val === wantedVal) {
					el.selected = true;
					found = true;
				}
				cciSelect.appendChild(el);
			});
			if (!found && cciSelect.options.length > 0)
				cciSelect.options[0].selected = true;
		}
		rebuildCciSelect(initNpu, initCci);

		npuSelect.addEventListener('change', function() {
			rebuildCciSelect(parseInt(npuSelect.value, 10), cciSelect.value);
		});

		var npptSelect = E('select', { 'class': 'cbi-input-select', 'id': 'zte-oc-nppt' },
			NPPT_CHOICES.map(function(c) {
				var opt = E('option', { 'value': String(c.val) }, c.label);
				if (c.val === initNppt) opt.selected = true;
				return opt;
			}));

		var bootCheck = E('input', {
			'type': 'checkbox',
			'id': 'zte-oc-boot',
			'checked': cfg.enabled ? 'checked' : null
		});

		var delayInput = E('input', {
			'type': 'number',
			'class': 'cbi-input-text',
			'id': 'zte-oc-delay',
			'min': '10',
			'max': '120',
			'value': String(cfg.boot_delay || 25),
			'style': 'width: 90px;'
		});

		function collectForm() {
			var delayVal = parseInt(delayInput.value, 10);
			if (isNaN(delayVal) || delayVal < 10) delayVal = 10;
			if (delayVal > 120) delayVal = 120;
			return {
				npu_freq: parseInt(npuSelect.value, 10),
				cci_mode: cciSelect.value,
				nppt_freq: parseInt(npptSelect.value, 10),
				enabled: !!bootCheck.checked,
				boot_delay: delayVal
			};
		}

		function closeConfirmModal() {
			if (confirmTimer) {
				window.clearInterval(confirmTimer);
				confirmTimer = null;
			}
			modalOpen = false;
			ui.hideModal();
		}

		function showConfirmModal(req, applyRes) {
			modalOpen = true;
			var rem = (applyRes && applyRes.status && applyRes.status.rollback)
				? (applyRes.status.rollback.remaining || 20) : 20;
			var live = (applyRes && applyRes.status && applyRes.status.live) || {};
			var countdownEl = E('strong', {}, String(rem));
			var modalErrEl = E('div', { 'class': 'zte-oc-banner' });

			var rollbackBtn = E('button', {
				'type': 'button',
				'class': 'btn cbi-button-reset',
				'click': function() {
					rollbackBtn.disabled = true;
					confirmBtn.disabled = true;
					callRollback(false).then(function(r) {
						closeConfirmModal();
						if (r && r.status) updateTelemetry(r.status);
						setBanner('info', _('Rolled back to previous clock settings.'));
					}).catch(function(err) {
						rollbackBtn.disabled = false;
						confirmBtn.disabled = false;
						modalErrEl.className = 'zte-oc-banner err';
						modalErrEl.textContent = String(err.message || err);
					});
				}
			}, _('Rollback Now'));

			var confirmBtn = E('button', {
				'type': 'button',
				'class': 'btn cbi-button-positive important',
				'click': function() {
					rollbackBtn.disabled = true;
					confirmBtn.disabled = true;
					callConfirm(req.npu_freq, req.cci_mode, req.nppt_freq, req.enabled, req.boot_delay)
						.then(function(r) {
							closeConfirmModal();
							if (r && r.ok) {
								if (r.status) updateTelemetry(r.status);
								setBanner('ok', _('Clock configuration confirmed and saved. SQM/PLCR and WDT have been recalibrated automatically.'));
							} else {
								setBanner('err', (r && r.error) || _('Failed to confirm configuration.'));
							}
						}).catch(function(err) {
							rollbackBtn.disabled = false;
							confirmBtn.disabled = false;
							modalErrEl.className = 'zte-oc-banner err';
							modalErrEl.textContent = String(err.message || err);
						});
				}
			}, _('Confirm & Save'));

			ui.showModal(_('Confirm New Clock Frequencies'), [
				E('p', {}, [
					_('New frequencies are live now. Please confirm within '),
					countdownEl,
					_(' seconds, otherwise the router will automatically roll back to the previous clocks:')
				]),
				E('ul', {}, [
					E('li', {}, 'NPU PPU: ' + fmtMhz(live.ppu_khz) + ' · SE/TM: ' + fmtMhz(live.se_khz)),
					E('li', {}, 'CCI Bus: ' + fmtMhz(live.cci_khz) + ' (mux=' + (live.cci_mux != null ? live.cci_mux : '--') + ')'),
					E('li', {}, 'NPPT / WOE1: ' + fmtMhz(live.nppt_khz)),
					E('li', {}, 'SQM / PLCR: ' + (live.police_bps || '--') + ' bps/tok · Temp: ' + fmtTemp(applyRes && applyRes.status ? applyRes.status.temp_mc : null))
				]),
				modalErrEl,
				E('div', { 'class': 'button-row right' }, [
					rollbackBtn,
					confirmBtn
				])
			], 'cbi-modal', 'zte-oc-modal');

			confirmTimer = window.setInterval(function() {
				rem -= 1;
				if (rem <= 0) {
					closeConfirmModal();
					callStatus().then(function(st) {
						updateTelemetry(st);
						setBanner('info', _('Confirmation timed out; router automatically rolled back to previous clocks.'));
					}).catch(function() {});
					return;
				}
				countdownEl.textContent = String(rem);
			}, 1000);
		}

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button-apply important',
			'click': function() {
				var req = collectForm();
				setBanner('info', _('Applying frequencies with 20s automatic rollback guard...'));
				applyBtn.disabled = true;
				stockBtn.disabled = true;
				callTestApply(req.npu_freq, req.cci_mode, req.nppt_freq, req.enabled, req.boot_delay)
					.then(function(res) {
						applyBtn.disabled = false;
						stockBtn.disabled = false;
						if (!res || !res.ok) {
							setBanner('err', (res && res.error) || _('Frequency apply failed.'));
							return;
						}
						if (res.status) updateTelemetry(res.status);
						setBanner(null, '');
						showConfirmModal(req, res);
					}).catch(function(err) {
						applyBtn.disabled = false;
						stockBtn.disabled = false;
						setBanner('err', _('RPC failed (router may have rolled back or rebooted): ') + String(err.message || err));
					});
			}
		}, _('Test & Apply (20s Safe Confirm)'));

		var stockBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button-reset',
			'click': function() {
				applyBtn.disabled = true;
				stockBtn.disabled = true;
				callRollback(true).then(function(res) {
					applyBtn.disabled = false;
					stockBtn.disabled = false;
					if (res && res.status) updateTelemetry(res.status);
					npuSelect.value = '688';
					rebuildCciSelect(688, 'auto');
					npptSelect.value = '416';
					bootCheck.checked = false;
					setBanner('ok', _('Restored to factory stock clocks (NPU 688 MHz / CCI 688 MHz / NPPT 416 MHz) and disabled boot overclock.'));
				}).catch(function(err) {
					applyBtn.disabled = false;
					stockBtn.disabled = false;
					setBanner('err', String(err.message || err));
				});
			}
		}, _('Restore Factory Clocks'));

		/* Preset quick buttons */
		function makePresetBtn(label, npu, cci, nppt) {
			return E('button', {
				'type': 'button',
				'class': 'btn cbi-button-neutral',
				'click': function() {
					npuSelect.value = String(npu);
					rebuildCciSelect(npu, cci);
					npptSelect.value = String(nppt);
				}
			}, label);
		}

		poll.add(function() {
			if (modalOpen)
				return Promise.resolve();
			return callStatus().then(function(st) {
				if (st && st.supported)
					updateTelemetry(st);
			}).catch(function() {});
		}, 3);

		return E('div', { 'class': 'cbi-map' }, [
			css,
			E('h2', {}, _('ZTE ZX279133 NPU / CCI Frequency Control')),
			E('div', { 'class': 'cbi-map-descr' },
				_('Adjust ZX279133 NPU (PPU 1x / SE·TM 1/2 / PVT 1/4), independent CCI bus mux (capped <= 800 MHz), and NPPT/WOE1 clocks. Ethernet SQM/SSCH, PLCR rate limits, and hardware watchdog automatically recalibrate on every change.')),
			bannerEl,
			cardsGrid,
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Quick Verified Presets')),
				E('div', { 'class': 'zte-oc-actions' }, [
					makePresetBtn(_('Stock (688 / 688 / 416)'), 688, 'auto', 416),
					makePresetBtn(_('CCI+SEC Sweet Spot (800 / 800 / 500)'), 800, 'sync', 500),
					makePresetBtn(_('High-Margin NPU (1000 / 500 / 500)'), 1000, '500', 500),
					makePresetBtn(_('Max Verified (1200 / 600 / 500)'), 1200, 'half', 500)
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Independent Clock Controls')),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title', 'for': 'zte-oc-npu' }, _('NPU PPU Frequency (pll_1376m)')),
					E('div', { 'class': 'cbi-value-field' }, [
						npuSelect,
						E('div', { 'class': 'cbi-value-description' },
							_('Synchronously scales PPU (1x), SE/PLCR/Eth TM (1/2), and PVT (1/4). Verified up to 1200 MHz on SG350H silicon; 1250 MHz (2500 MHz VCO) is blocked in kernel.'))
					])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title', 'for': 'zte-oc-cci' }, _('CCI Bus Frequency (Independent Mux)')),
					E('div', { 'class': 'cbi-value-field' }, [
						cciSelect,
						E('div', { 'class': 'cbi-value-description' },
							_('Independent TOPCRM mux. 500 MHz (mux 7) is completely decoupled from NPU. Options exceeding the 800 MHz safe ceiling (825 MHz physical wall) are automatically filtered out.'))
					])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title', 'for': 'zte-oc-nppt' }, _('NPPT / WOE1 / PON USCH Frequency')),
					E('div', { 'class': 'cbi-value-field' }, [
						npptSelect,
						E('div', { 'class': 'cbi-value-description' },
							_('Decoupled from NPU core. Primarily benefits Wi-Fi WOE1 offload and 10G PON upstream USCH scheduling.'))
					])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title', 'for': 'zte-oc-boot' }, _('Apply on Boot (Crash-Loop Protected)')),
					E('div', { 'class': 'cbi-value-field' }, [
						E('label', { 'style': 'display: inline-flex; align-items: center; gap: 8px;' }, [
							bootCheck,
							_('Enable automatic apply after boot delay (s): ')
						]),
						delayInput,
						E('div', { 'class': 'cbi-value-description' },
							_('Only persisted after clicking Confirm & Save. If a boot crashes during the 15s settle window, the init script automatically disables overclocking on the next boot.'))
					])
				]),
				E('div', { 'class': 'zte-oc-actions' }, [
					applyBtn,
					stockBtn
				]),
				E('div', { 'class': 'zte-oc-note' },
					_('Note: Cortex-A53 CPU core voltage (vcc0v8_a53) is physically capped at 881 mV by the external PWM divider (0% duty), so CPU overclocking above 1.3 GHz is intentionally excluded here.'))
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
