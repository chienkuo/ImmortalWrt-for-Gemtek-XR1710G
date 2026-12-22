// SPDX-License-Identifier: GPL-2.0-only
// Airoha OpenNPU RV32 8-hart coprocessor dashboard: 3s live polling, datapath
// pipeline, offload role toggle strip, 4x2 hart telemetry grid with modal
// confirmations, and collapsible mailbox diagnostics.

'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require ui';
'require airoha-ui.ui as ahui';

var callOverview = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'overview',
	params: []
});

var callSetRole = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'setRole',
	params: ['hart', 'role']
});

var callResetHart = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'resetHart',
	params: ['hart']
});

var callSetPower = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'setPower',
	params: ['hart', 'on']
});

var callDpiSelftest = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'dpiSelftest',
	params: []
});

var callSetSched = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'setSched',
	params: ['mode', 'bg_budget_us', 'hot_thresh_x10', 'worker_mask']
});

var callSchedPing = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'schedPing',
	params: ['prio']
});

var callTcnSelftest = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'tcnSelftest',
	params: []
});

var callTcnReset = rpc.declare({
	object: 'luci.airoha-npu',
	method: 'tcnReset',
	params: []
});

var ROLE_LABELS = [
	_('Off'),
	_('Supervisor'),
	_('Wi-Fi RX / WFO'),
	_('Wi-Fi TX / WFO'),
	_('xPON DBA'),
	_('Tunnel Encap'),
	_('IPTV M2U'),
	_('SQM Uplink'),
	_('TR-471 Speedtest'),
	_('DPI & Audit'),
	_('SQM Downlink'),
	_('Tunnel Decap')
];

var MT7996_HART_ROLES = {
	0: _('Supervisor & TDMA Done'),
	1: _('RRO Refill (5 Rings)'),
	2: _('WFO TX / TDMA RX'),
	3: _('HostADPT Slow-Path'),
	4: _('TXFREE v3 Reclaim'),
	5: _('RRO Part 2 → TDMA TX'),
	6: _('RRO Part 1 (ind_cmd)'),
	7: _('Tunnel / SQM')
};

var OFFLOAD_FEATURES = [
	{ id: 'dpi', role: 9, defaultHart: 1, label: _('DPI & Audit'), desc: _('L7 SNI, HTTP, P2P classification and audit aggregation') },
	{ id: 'tunnel_decap', role: 11, defaultHart: 2, label: _('Tunnel Decap'), desc: _('VXLAN, SRv6, and MAP-T decapsulation') },
	{ id: 'sqm_dl', role: 10, defaultHart: 3, label: _('SQM Downlink'), desc: _('LAN FQ-CoDel active queue shaping offload') },
	{ id: 'dba', role: 4, defaultHart: 4, label: _('xPON DBA'), desc: _('Dynamic bandwidth allocation and OAM') },
	{ id: 'tunnel_encap', role: 5, defaultHart: 5, label: _('Tunnel Encap'), desc: _('VXLAN, SRv6, and MAP-T encapsulation') },
	{ id: 'm2u', role: 6, defaultHart: 6, label: _('IPTV M2U'), desc: _('Multicast-to-unicast replication offload') },
	{ id: 'sqm_ul', role: 7, defaultHart: 7, label: _('SQM Uplink'), desc: _('WAN FQ-CoDel active queue shaping offload') },
	{ id: 'wfo', role: 2, defaultHart: 2, label: _('Wi-Fi WFO'), desc: _('Wi-Fi 7 hardware offload (HW-RRO v3.0 / FE TDMA)'), needsWifi: true }
];

var READY_MAGIC = 0x4F4E5055;

function isMt7996Wfo(hw, wp) {
	if (hw && typeof hw === 'object') {
		if (Number(hw.cap_mt7996_wfo) === 1 || Number(hw.wfo_present) === 1)
			return true;
		if (String(hw.wifi_profile_name || '') === 'mt7996')
			return true;
	}
	return wp === 1 && hw && Number(hw.wfo_compat_ver) > 0;
}

function isWfoPipelineActive(hw) {
	return !!(hw && typeof hw === 'object' &&
		(Number(hw.wfo_rro_active) === 1 || Number(hw.wfo_tx_active) === 1 ||
		 Number(hw.wfo_slow_active) === 1));
}

function fmtWfoVer(ver) {
	if (!isNum(ver) || ver <= 0)
		return '';
	return '0.' + String(Math.round(ver));
}

function formatProfileBadge(hw, wp) {
	if (isMt7996Wfo(hw, wp)) {
		var v = hw && isNum(hw.wfo_compat_ver) && hw.wfo_compat_ver > 0
			? (' ' + fmtWfoVer(hw.wfo_compat_ver))
			: '';
		return { text: 'MT7996 BE19000' + v, tone: 'accent' };
	}
	if (hw && String(hw.wifi_profile_name || '') === 'mt7992')
		return { text: 'MT7992 WFO', tone: 'accent' };
	if (wp === 2)
		return { text: 'MT7992 WFO', tone: 'accent' };
	if (wp === 1)
		return { text: 'Eagle WFO', tone: 'accent' };
	return { text: 'NOWIFI', tone: '' };
}

function isNum(v) {
	return typeof v === 'number' && isFinite(v);
}

function callSafe(fn) {
	return Promise.resolve().then(fn).then(null, function (err) {
		return { __rpcError: (err && err.message) ? err.message : '' };
	});
}

function roleLabel(role) {
	return (role != null && ROLE_LABELS[role]) ? ROLE_LABELS[role] : _('Unknown');
}

function boxErrorText(box) {
	if (box && box.__rpcError)
		return _('RPC request failed') + (box.__rpcError ? ': ' + box.__rpcError : '');
	if (box && box.error)
		return box.error;
	return _('no data');
}

function fmtCount(v) {
	return isNum(v) ? ahui.fmtNum(v) : '-';
}

function readUtilPct(rec) {
	if (!rec || rec.online !== true || rec.clock_on === false)
		return null;
	if (isNum(rec.util_pct))
		return Math.max(0, Math.min(100, rec.util_pct));
	if (isNum(rec.busy_pct_x10))
		return Math.max(0, Math.min(100, rec.busy_pct_x10 / 10));
	return null;
}

function formatAppDetail(a) {
	if (!a) return '-';
	var app = a.app || a.role_name || '';
	var role = a.role;
	if (role === 9 || app === 'dpi') {
		return _('SNI %s · HTTP %s · P2P %s · Rules %s · Audit %s/%s').format(
			fmtCount(a.aux0), fmtCount(a.aux1), fmtCount(a.aux2),
			fmtCount(a.aux3), fmtCount(a.aux4), fmtCount(a.aux5)
		);
	}
	if (role === 7 || role === 10 || app === 'sqm_ul' || app === 'sqm_dl') {
		var dir = (a.aux3 === 1 || role === 10 || app === 'sqm_dl') ? _('DL') : _('UL');
		return _('%s · Qlen %s · Flows %s · AQM %s · Ring %s · Deq %s').format(
			dir, fmtCount(a.aux0), fmtCount(a.aux2), fmtCount(a.aux1),
			fmtCount(a.aux5), fmtCount(a.aux4)
		);
	}
	if (role === 5 || role === 11 || app === 'tunnel_encap' || app === 'tunnel_decap') {
		var tdir = (a.aux5 === 1 || role === 11 || app === 'tunnel_decap') ? _('Decap') : _('Encap');
		return _('%s · Enc %s · Dec %s · Err(MTU %s / Fmt %s / Room %s)').format(
			tdir, fmtCount(a.aux0), fmtCount(a.aux1),
			fmtCount(a.aux2), fmtCount(a.aux3), fmtCount(a.aux4)
		);
	}
	if (role === 6 || app === 'm2u') {
		return _('%s · Seq %s').format(
			a.aux0 ? _('Enabled') : _('Standby'), fmtCount(a.aux1)
		);
	}
	if (role === 4 || app === 'dba') {
		return _('Demand %s · Grant %s · LMG Free %s').format(
			fmtCount(a.aux0), fmtCount(a.aux1), fmtCount(a.aux2)
		);
	}
	return app || '-';
}

function formatChipName(caps) {
	if (!caps || typeof caps !== 'object')
		return '';
	if (caps.chip_name != null && String(caps.chip_name).trim() !== '')
		return String(caps.chip_name).trim();
	var raw = caps.chip;
	if (raw == null)
		return '';
	var s = String(raw).trim();
	var num = /^\d+$/.test(s) ? parseInt(s, 10) : (/^0x[0-9a-f]+$/i.test(s) ? parseInt(s, 16) : NaN);
	if (num === 14 || num === 0x7581)
		return 'AN7581';
	if (num === 0x7583)
		return 'AN7583';
	if (num === 0x7552)
		return 'AN7552';
	return s;
}

function classifyDpiSelftest(data) {
	if (!data || typeof data !== 'object')
		return null;
	var detail = data.selftest_detail != null ? String(data.selftest_detail).trim() : '';
	var passed = data.selftest_passed != null ? data.selftest_passed
		: (data.selftest_pass != null ? data.selftest_pass
		: (data.selftest_ok != null ? data.selftest_ok : null));
	if (passed != null) {
		var ps = String(passed).trim();
		if (passed === 1 || passed === true || /^(pass|passed|ok|true|1)$/i.test(ps))
			return { status: 'pass', tone: 'ok', label: _('PASS'), raw: ps };
		if (passed === 0 || passed === false || /^(fail|failed|err|error|false|0)$/i.test(ps)) {
			if (detail.toLowerCase() === 'not_run')
				return { status: 'not_run', tone: '', label: _('Not Run'), raw: 'not_run' };
			return { status: 'fail', tone: 'err', label: _('FAIL'), raw: ps };
		}
	}
	if (detail.toLowerCase() === 'not_run')
		return { status: 'not_run', tone: '', label: _('Not Run'), raw: 'not_run' };
	var raw = data.selftest_result != null ? data.selftest_result
		: (data.selftest != null ? data.selftest
		: (data.last_result != null ? data.last_result : null));
	if (raw == null)
		return null;
	var s = String(raw).trim();
	if (raw === 1 || raw === true || /^(pass|passed|ok|true|1)$/i.test(s))
		return { status: 'pass', tone: 'ok', label: _('PASS'), raw: s };
	if (raw === 0 || raw === false || /^(fail|failed|err|error|false|0)$/i.test(s))
		return { status: 'fail', tone: 'err', label: _('FAIL'), raw: s };
	if (s.toLowerCase() === 'not_run')
		return { status: 'not_run', tone: '', label: _('Not Run'), raw: s };
	return { status: 'other', tone: 'warn', label: s.toUpperCase(), raw: s };
}

function formatDpiOffloadDetail(data) {
	if (!data || typeof data !== 'object')
		return '';
	if (data.selftest_detail != null && String(data.selftest_detail).trim() !== '')
		return String(data.selftest_detail).trim();
	var keys = Object.keys(data);
	var parts = [];
	for (var i = 0; i < keys.length && parts.length < 8; i++) {
		var k = keys[i];
		parts.push(k + '=' + String(data[k]));
	}
	return parts.join(' · ');
}

function parseMaskInt(v) {
	if (isNum(v))
		return Math.max(0, Math.floor(v));
	if (typeof v === 'string') {
		var s = v.trim();
		if (/^0x[0-9a-f]+$/i.test(s))
			return parseInt(s, 16);
		if (/^\d+$/.test(s))
			return parseInt(s, 10);
	}
	return 0;
}

function formatRoleMask(mask) {
	var m = parseMaskInt(mask);
	if (!m)
		return _('Off');
	var names = [];
	for (var r = 1; r < ROLE_LABELS.length; r++) {
		if (m & (1 << r))
			names.push(ROLE_LABELS[r]);
	}
	return names.length ? names.join(' + ') : ('0x' + m.toString(16));
}

return view.extend({
	render: function () {
		ahui.loadCss();

		var cards = {};
		var lastKey = '';
		var lastRes = null;
		var lastHarts = [];
		var prevHartHb = {};
		var hartUnchanged = {};
		var hartUtilHistory = {};
		var wifiProfile = null;
		var lastCaps = null;
		var lastMagic = null;
		var lastAppStats = [];
		var lastDpiOffload = null;
		var lastHw = null;
		var lastSched = null;
		var lastTcn = null;
		var selftestBusy = false;
		var selftestOutcome = null;
		var schedBusy = false;
		var tcnBusy = false;

		var headerSlot = E('div', {});
		var alertSlot = E('div', { 'class': 'ah-stack' });
		var msgSlot = E('div', {});
		var topoSlot = E('div', {});
		var kpiSlot = E('div', {});
		var wfoSlot = E('div', {});
		var featSlot = E('div', {});
		var grid = E('div', { 'class': 'ah-grid ah-grid-4' });
		var schedSlot = E('div', {});
		var tcnSlot = E('div', {});
		var appStatsSlot = E('div', {});
		var diagSlot = E('div', {});

		function getPowerOffSafeMask() {
			if (lastHw && lastHw.power_off_safe_mask != null)
				return parseMaskInt(lastHw.power_off_safe_mask);
			return 0x02; /* Hart 0 = supervisor; AN758x Harts 2..7 cannot re-wake via BOOT_TRIGGER=2 */
		}

		function isPowerOffSafe(hart) {
			if (hart === 0)
				return false;
			return (getPowerOffSafeMask() & (1 << hart)) !== 0;
		}

		function isHartWfoLocked(hart) {
			return isMt7996Wfo(lastHw, wifiProfile) && hart >= 1 && hart <= 6;
		}

		function showGlobalMsg(text, tone) {
			dom.content(msgSlot, text ? ahui.notice(text, tone) : '');
		}

		function confirmModal(title, desc, confirmLabel, kind, onConfirm) {
			var okBtn = ahui.button(confirmLabel, {
				kind: kind || 'danger',
				onClick: function () {
					ui.hideModal();
					onConfirm();
				}
			});
			ui.showModal(title, [
				E('div', { 'class': 'ah-modal-body ah-page', style: 'padding:0;gap:12px' }, [
					E('p', { style: 'margin:0;font-size:13px;color:var(--ah-text-2)' }, desc),
					E('div', { 'class': 'ah-modal-actions' }, [
						ahui.button(_('Cancel'), { onClick: ui.hideModal }),
						okBtn
					])
				])
			]);
		}

		function setBusy(st, busy) {
			var rec = st.lastRec;
			var wfoLocked = isHartWfoLocked(st.hart) && isWfoPipelineActive(lastHw);
			var pwrBlocked = !rec || typeof rec.clock_on !== 'boolean' ||
				(rec.clock_on === true && !isPowerOffSafe(st.hart));
			st.busy = busy;
			st.applyBtn.disabled = busy || wfoLocked;
			st.resetBtn.disabled = busy || st.hart === 0;
			st.testBtn.disabled = busy || st.hart === 0;
			st.select.disabled = busy || wfoLocked;
			st.powerBtn.disabled = busy || pwrBlocked;
		}

		function setCardMsg(st, text, tone) {
			if (!text) {
				st.msg.textContent = '';
				st.msg.style.display = 'none';
				return;
			}
			st.msg.style.display = 'block';
			st.msg.textContent = text;
			st.msg.style.color = tone === 'ok' ? 'var(--ah-ok)' : (tone === 'err' ? 'var(--ah-err)' : 'var(--ah-text-3)');
		}

		var sleepBtn = ahui.button(_('Sleep Idle Harts'), {
			icon: 'power',
			onClick: function () {
				var targets = [];
				var skippedGuarded = 0;
				Object.keys(cards).forEach(function (id) {
					var st = cards[id];
					if (st.lastRec && st.lastRec.role === 0 && st.lastRec.clock_on === true) {
						if (isPowerOffSafe(st.hart))
							targets.push(st);
						else
							skippedGuarded++;
					}
				});
				if (!targets.length) {
					if (skippedGuarded > 0)
						showGlobalMsg(_('Idle Harts 2..7 stay clocked in role Off on AN758x stepping so they remain recoverable and usable by the work-stealing pool.'), '');
					else
						showGlobalMsg(_('No idle hart has its clock powered on.'), '');
					return;
				}
				confirmModal(
					_('Sleep Idle Harts'),
					_('Power off %d idle hart(s) now?').format(targets.length),
					_('Power Off'),
					'danger',
					function () {
						sleepBtn.disabled = true;
						showGlobalMsg(_('Powering off idle harts'), '');
						var failed = [];
						var chain = Promise.resolve();
						targets.forEach(function (st) {
							chain = chain.then(function () {
								return callSafe(function () { return callSetPower(st.hart, 0); }).then(function (r) {
									if (!r || !r.ok) failed.push(st.hart);
								});
							});
						});
						chain.then(function () {
							sleepBtn.disabled = false;
							if (failed.length)
								showGlobalMsg(_('Some harts could not be powered off') + ': ' + failed.join(', '), 'err');
							else
								showGlobalMsg(_('Idle harts powered off'), 'ok');
							refresh();
						});
					}
				);
			}
		});

		function renderHeader(onlineCount, totalCount) {
			var magicOk = isNum(lastMagic) && lastMagic === READY_MAGIC;
			var fwText = isNum(lastMagic)
				? ('FW 0x' + lastMagic.toString(16).toUpperCase())
				: _('FW Offline');
			var prof = formatProfileBadge(lastHw, wifiProfile);
			var badges = [
				ahui.pill(fwText, magicOk ? 'accent' : (isNum(lastMagic) ? 'warn' : '')),
				ahui.pill(
					_('Active Harts') + ' ' + onlineCount + ' / ' + totalCount,
					onlineCount > 0 ? 'ok' : (totalCount > 0 ? 'warn' : '')
				),
				ahui.pill(prof.text, prof.tone)
			];
			if (lastHw && isNum(lastHw.cpu_mhz) && lastHw.cpu_mhz > 0)
				badges.push(ahui.pill(String(Math.round(lastHw.cpu_mhz)) + ' MHz', 'ok'));
			if (lastHw && Number(lastHw.cap_dual_abi) === 1)
				badges.push(ahui.pill(_('Dual-ABI'), 'accent'));

			var chipLabel = formatChipName(lastCaps);
			var sub = chipLabel
				? (chipLabel + (lastCaps.revision != null ? ' rev ' + lastCaps.revision : '') + ' OpenNPU RV32 Coprocessor Cluster')
				: _('OpenNPU RV32 Coprocessor Cluster');

			dom.content(headerSlot, ahui.header(_('NPU Coprocessor'), {
				icon: 'cpu',
				subtitle: sub,
				badges: badges,
				actions: [
					sleepBtn,
					ahui.button(_('Refresh'), { icon: 'refresh', onClick: refresh })
				]
			}));
		}

		function updateWatchdog(rec) {
			var id = rec.hart;
			var hb = isNum(rec.heartbeat) ? rec.heartbeat : null;
			if (rec.online !== true || rec.clock_on === false || hb == null) {
				prevHartHb[id] = null;
				hartUnchanged[id] = 0;
				return 'off';
			}
			var prev = prevHartHb[id];
			if (prev == null || hb !== prev) {
				hartUnchanged[id] = 0;
			} else {
				hartUnchanged[id] = (hartUnchanged[id] || 0) + 1;
			}
			prevHartHb[id] = hb;
			return hartUnchanged[id] >= 2 ? 'stall' : 'ok';
		}

		function renderTopology(onlineCount, totalSlots, avgUtilText, totalTimeouts) {
			var ppePresent = !(lastCaps && lastCaps.ppe2 === false);
			var magicOk = isNum(lastMagic) && lastMagic === READY_MAGIC;
			var timeoutText = totalTimeouts != null ? ahui.fmtNum(totalTimeouts) : '-';
			var qdmaTone = !magicOk ? '' : (totalTimeouts > 0 ? 'warn' : 'ok');
			var mt7996 = isMt7996Wfo(lastHw, wifiProfile);
			var mhzSuffix = (lastHw && isNum(lastHw.cpu_mhz) && lastHw.cpu_mhz > 0)
				? (' · ' + Math.round(lastHw.cpu_mhz) + ' MHz') : '';
			var sramTotal = (lastHw && isNum(lastHw.sram_total_kb) && lastHw.sram_total_kb > 0)
				? Math.round(lastHw.sram_total_kb) : null;

			var flowNodes = mt7996 ? [
				{
					title: _('PCIe WFDMA (MT7996)'),
					value: isWfoPipelineActive(lastHw) ? _('HW-RRO v3.0') : _('Standby'),
					sub: _('Dual-HIF Wi-Fi 7 BE19000'),
					tone: isWfoPipelineActive(lastHw) ? 'ok' : '',
					active: isWfoPipelineActive(lastHw)
				},
				{
					title: _('OpenNPU WFO'),
					value: onlineCount + ' / ' + totalSlots + ' ' + _('Harts'),
					sub: _('FE TDMA + HostADPT') + mhzSuffix,
					tone: onlineCount > 0 ? 'accent' : 'warn',
					active: onlineCount > 0
				},
				{
					title: _('FE / PPE1+2'),
					value: ppePresent ? _('16K SRAM') : _('SW Path'),
					sub: _('32K FOE hardware offload'),
					tone: ppePresent ? 'ok' : 'warn',
					active: ppePresent
				},
				{
					title: _('GDM / xPON'),
					value: _('Load %s').format(avgUtilText),
					sub: _('Timeouts %s · Dual-ABI').format(timeoutText),
					tone: qdmaTone,
					active: magicOk
				}
			] : [
				{
					title: _('GDM / xPON'),
					value: _('MAC Ingress'),
					sub: _('Optical and Ethernet frames'),
					tone: 'ok',
					active: true
				},
				{
					title: _('FE / PPE2'),
					value: ppePresent ? _('16K SRAM') : _('SW Path'),
					sub: _('Hardware flow classification'),
					tone: ppePresent ? 'ok' : 'warn',
					active: ppePresent
				},
				{
					title: _('OpenNPU Cluster'),
					value: onlineCount + ' / ' + totalSlots + ' ' + _('Harts'),
					sub: (magicOk ? _('FW 0x4F4E5055 ready') : _('Awaiting firmware ready')) + mhzSuffix,
					tone: onlineCount > 0 ? 'accent' : 'warn',
					active: onlineCount > 0
				},
				{
					title: _('QDMA / Host'),
					value: _('Load %s').format(avgUtilText),
					sub: sramTotal != null
						? _('%d KiB SRAM · Timeouts %s').format(sramTotal, timeoutText)
						: _('Timeouts %s · 256×256 ring').format(timeoutText),
					tone: qdmaTone,
					active: magicOk
				}
			];

			var cardBody = [ahui.topologyFlow(flowNodes)];

			if (lastHw && Number(lastHw.online) === 1) {
				var mainKb = isNum(lastHw.main_sram_kb) ? Math.round(lastHw.main_sram_kb) : 480;
				var l2cKb = isNum(lastHw.l2c_sram_kb) ? Math.round(lastHw.l2c_sram_kb) : 0;
				var dsramKb = isNum(lastHw.dsram_kb) ? Math.round(lastHw.dsram_kb) : 32;
				var totKb = Math.max(mainKb + l2cKb + dsramKb, isNum(lastHw.sram_total_kb) ? Math.round(lastHw.sram_total_kb) : 0);

				var sramSegs = [
					{ label: _('Main SRAM'), value: mainKb, text: mainKb + ' KiB', tone: 'accent' }
				];
				if (l2cKb > 0)
					sramSegs.push({ label: _('L2C-SRAM (0x3e880000)'), value: l2cKb, text: l2cKb + ' KiB', tone: 'ok' });
				sramSegs.push({ label: _('Local DSRAM'), value: dsramKb, text: dsramKb + ' KiB', tone: 'warn', opacity: 0.85 });

				var capPills = [];
				if (Number(lastHw.cap_l2c_sram) === 1)
					capPills.push(ahui.pill(_('L2C-SRAM 256 KiB'), 'ok'));
				if (Number(lastHw.cap_gdma) === 1)
					capPills.push(ahui.pill(_('HW GDMA'), 'ok'));
				if (Number(lastHw.cap_hw_mutex_v2) === 1)
					capPills.push(ahui.pill(_('HW Mutex v2'), 'ok'));
				if (Number(lastHw.cap_dual_abi) === 1)
					capPills.push(ahui.pill(_('Dual-ABI (mt76 + OpenNPU)'), 'accent'));
				if (Number(lastHw.cap_ppe_compat) === 1)
					capPills.push(ahui.pill(_('PPE1/2 Compat'), 'accent'));
				if (Number(lastHw.cap_sched_pool) === 1)
					capPills.push(ahui.pill(_('SPSC Pool'), 'ok'));
				if (Number(lastHw.cap_tcn_q16) === 1)
					capPills.push(ahui.pill(_('Q16 1D-TCN'), 'ok'));
				if (Number(lastHw.cap_mt7996_wfo) === 1)
					capPills.push(ahui.pill(_('MT7996 WFO %s').format(fmtWfoVer(lastHw.wfo_compat_ver) || 'v3'), 'accent'));

				var stdMbox = isNum(lastHw.std_mbox_rx_cnt) ? Math.round(lastHw.std_mbox_rx_cnt) : 0;
				var ppeCmds = isNum(lastHw.ppe_compat_cmds) ? Math.round(lastHw.ppe_compat_cmds) : 0;

				cardBody.push(E('div', {
					'class': 'ah-stack',
					style: 'gap:10px;padding:10px 12px;border-radius:8px;background:var(--ah-elevated)'
				}, [
					E('div', { 'class': 'ah-between', style: 'flex-wrap:wrap;gap:8px' }, [
						E('span', { style: 'font-size:12px;font-weight:600;color:var(--ah-text)' },
							_('On-Chip Zero-Wait SRAM (%d KiB)').format(totKb)),
						E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-3)' },
							_('Mainline Mbox RX %s · PPE Compat %s').format(fmtCount(stdMbox), fmtCount(ppeCmds)))
					]),
					ahui.stackedBar(sramSegs, totKb, { legend: true }),
					capPills.length ? E('div', { 'class': 'ah-row', style: 'gap:6px;flex-wrap:wrap' }, capPills) : ''
				]));
			}

			dom.content(topoSlot, ahui.card(_('OpenNPU Datapath Pipeline'), cardBody, { compact: true, icon: 'layers' }));
		}

		function renderWfoPanel(hw) {
			if (!isMt7996Wfo(hw, wifiProfile)) {
				dom.content(wfoSlot, '');
				return;
			}
			var hasTelem = hw && Number(hw.wfo_present) === 1;
			var verText = fmtWfoVer(hw && (hw.wfo_ver || hw.wfo_compat_ver)) || '0.1111';
			var active = isWfoPipelineActive(hw);

			var statusPills = [
				ahui.pill('WFO ' + verText, 'accent'),
				ahui.pill(active ? _('Pipeline Active') : _('Standby (Awaiting mt7996e)'), active ? 'ok' : ''),
				ahui.pill(Number(hw && hw.wfo_rro_active) === 1 ? _('HW-RRO v3.0 ON') : _('HW-RRO v3.0 Idle'),
					Number(hw && hw.wfo_rro_active) === 1 ? 'ok' : ''),
				ahui.pill(Number(hw && hw.wfo_tx_active) === 1 ? _('FE TDMA TX/RX ON') : _('FE TDMA Idle'),
					Number(hw && hw.wfo_tx_active) === 1 ? 'ok' : ''),
				ahui.pill(Number(hw && hw.wfo_slow_active) === 1 ? _('HostADPT ON') : _('HostADPT Idle'),
					Number(hw && hw.wfo_slow_active) === 1 ? 'ok' : '')
			];
			if (Number(hw && hw.wfo_stop_req) === 1)
				statusPills.push(ahui.pill(_('Stop Requested'), 'warn'));

			var body = [
				E('div', {
					'class': 'ah-between',
					style: 'flex-wrap:wrap;gap:8px;padding:10px 12px;border-radius:8px;background:var(--ah-elevated)'
				}, [
					E('div', { 'class': 'ah-row', style: 'gap:6px;flex-wrap:wrap' }, statusPills),
					E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-2)' },
						_('mt76 Mailbox Cmds: %s').format(fmtCount(hw && hw.wfo_mbox_cmds)))
				])
			];

			if (hasTelem) {
				var rxTot = Math.max(1, Number(hw.wfo_rx_buf_total) || 16384);
				var rxFree = Math.min(rxTot, Math.max(0, Number(hw.wfo_rx_buf_free) || 0));
				var rxUsed = rxTot - rxFree;

				var txTot = Math.max(1, Number(hw.wfo_tx_buf_total) || 16384);
				var txFree = Math.min(txTot, Math.max(0, Number(hw.wfo_tx_buf_free) || 0));
				var txUsed = txTot - txFree;

				var pgTot = Math.max(1, Number(hw.wfo_pg_buf_total) || 8192);
				var pgFree = Math.min(pgTot, Math.max(0, Number(hw.wfo_pg_buf_free) || 0));
				var pgUsed = pgTot - pgFree;

				var rxTone = (rxUsed / rxTot) > 0.85 ? 'err' : ((rxUsed / rxTot) > 0.65 ? 'warn' : 'ok');
				var txTone = (txUsed / txTot) > 0.85 ? 'err' : ((txUsed / txTot) > 0.65 ? 'warn' : 'accent');
				var pgTone = (pgUsed / pgTot) > 0.85 ? 'err' : ((pgUsed / pgTot) > 0.65 ? 'warn' : 'ok');

				body.push(E('div', { 'class': 'ah-grid ah-grid-3', style: 'gap:12px' }, [
					ahui.capacityBar(rxUsed, rxTot, {
						label: _('RX BufID Pool (16K)'),
						rightText: _('%s / %s used · %s free').format(fmtCount(rxUsed), fmtCount(rxTot), fmtCount(rxFree)),
						tone: rxTone
					}),
					ahui.capacityBar(txUsed, txTot, {
						label: _('TX HW Token Pool'),
						rightText: _('%s / %s used · %s free').format(fmtCount(txUsed), fmtCount(txTot), fmtCount(txFree)),
						tone: txTone
					}),
					ahui.capacityBar(pgUsed, pgTot, {
						label: _('MSDU_PG Pool (8K)'),
						rightText: _('%s / %s used · %s free').format(fmtCount(pgUsed), fmtCount(pgTot), fmtCount(pgFree)),
						tone: pgTone
					})
				]));

				var rroFast = Number(hw.wfo_rro_msdus_fast) || 0;
				var rroSlow = Number(hw.wfo_rro_msdus_slow) || 0;
				var txFast = Number(hw.wfo_tx_fast_pkts) || 0;
				var txSlow = Number(hw.wfo_tx_slow_pkts) || 0;
				var failSum = (Number(hw.wfo_pool_rx_fail) || 0) +
					(Number(hw.wfo_pool_tx_fail) || 0) + (Number(hw.wfo_pool_pg_fail) || 0);

				body.push(ahui.kpiGrid([
					ahui.kpiCard({
						label: _('RRO v3.0 RX MSDUs'),
						value: fmtCount(rroFast + rroSlow),
						icon: 'activity',
						sub: _('Fast %s · Slow %s · IND %s · ACK_SN %s').format(
							fmtCount(rroFast), fmtCount(rroSlow),
							fmtCount(hw.wfo_rro_ind_cmds), fmtCount(hw.wfo_rro_ack_sn)
						)
					}),
					ahui.kpiCard({
						label: _('FE TDMA ↔ PPE1/2'),
						value: fmtCount(hw.wfo_tdma_tx_enq),
						icon: 'layers',
						sub: _('PPE Hit %s · Miss %s · TDMA RX %s').format(
							fmtCount(hw.wfo_tdma_fast_free),
							fmtCount(hw.wfo_tdma_ppe_miss),
							fmtCount(hw.wfo_tdma_rx_pkts)
						)
					}),
					ahui.kpiCard({
						label: _('Wi-Fi 7 TX Offload'),
						value: fmtCount(txFast + txSlow),
						icon: 'cpu',
						sub: _('Fast %s · Slow %s · HostADPT TX %s').format(
							fmtCount(txFast), fmtCount(txSlow), fmtCount(hw.wfo_hadpt_tx_pkts)
						)
					}),
					ahui.kpiCard({
						label: _('TXFREE v3 Reclaimed'),
						value: fmtCount(hw.wfo_txfree_tokens),
						icon: 'server',
						sub: _('Events %s · Pool Drops %s · Slow RX %s').format(
							fmtCount(hw.wfo_txfree_events), fmtCount(failSum), fmtCount(hw.wfo_hadpt_rx_pkts)
						)
					})
				], 4));
			} else {
				body.push(E('div', { 'class': 'ah-empty' },
					_('MT7996 WFO firmware active; waiting for live telemetry snapshot from /proc/airoha_npu/hw.')));
			}

			dom.content(wfoSlot, ahui.card(_('MT7996 (BE19000) Wi-Fi 7 WFO Offload Engine'), body, {
				compact: true,
				icon: 'wifi',
				subtitle: _('Clean-room HW-RRO v3.0, FE TDMA zero-copy PPE fast-path, and HostADPT slow-path telemetry')
			}));
		}

		function renderFeatureStrip(list) {
			var visibleFeatures = OFFLOAD_FEATURES.filter(function (f) {
				return !f.needsWifi || (wifiProfile != null && wifiProfile > 0);
			});
			var featCards = visibleFeatures.map(function (f) {
				var matched = null;
				for (var i = 0; i < list.length; i++) {
					if (list[i].role === f.role) {
						matched = list[i];
						break;
					}
				}
				var isOn = !!matched;
				var wifiBlocked = !!f.needsWifi && (wifiProfile == null || wifiProfile === 0);
				var targetHart = matched ? matched.hart : f.defaultHart;
				var wfoLocked = isHartWfoLocked(targetHart) && isWfoPipelineActive(lastHw);

				var sw = ahui.toggleSwitch(isOn, function (nextOn) {
					var nextRole = nextOn ? f.role : 0;
					showGlobalMsg(_('Applying role') + ' (' + f.label + ' → Hart ' + targetHart + ')', '');
					callSafe(function () {
						return callSetRole(targetHart, nextRole);
					}).then(function (r) {
						if (r && r.ok) {
							showGlobalMsg(f.label + ': ' + (nextOn ? _('Enabled on Hart %d').format(targetHart) : _('Disabled')), 'ok');
						} else {
							showGlobalMsg((r && r.error) || _('Role change failed'), 'err');
						}
						refresh();
					});
				}, { disabled: wifiBlocked || wfoLocked || !list.length });

				return E('div', { 'class': 'ah-card ah-card-compact', style: 'gap:8px;padding:12px 14px' }, [
					E('div', { 'class': 'ah-between', style: 'gap:8px' }, [
						E('span', { style: 'font-size:13px;font-weight:600;color:var(--ah-text)' }, f.label),
						sw
					]),
					E('div', { style: 'font-size:11px;color:var(--ah-text-3);line-height:1.35' },
						wfoLocked ? _('Reserved by active MT7996 WFO pipeline') : (wifiBlocked ? _('Unavailable without Wi-Fi profile') : f.desc)),
					E('div', { 'class': 'ah-between', style: 'margin-top:auto' }, [
						ahui.pill(isOn ? ('Hart ' + targetHart) : _('Off'), isOn ? 'accent' : ''),
						E('span', { 'class': 'ah-mono', style: 'font-size:11px;color:var(--ah-text-3)' }, 'role ' + f.role)
					])
				]);
			});

			dom.content(featSlot, ahui.card(_('Offload Role Control'), [
				E('div', { 'class': 'ah-grid', style: 'grid-template-columns:repeat(auto-fit, minmax(190px, 1fr));gap:12px' }, featCards)
			], {
				compact: true,
				icon: 'sliders',
				subtitle: _('Toggle OpenNPU coprocessor roles across assigned RV32 harts')
			}));
		}

		function findHart(ov, hart) {
			if (!ov || !ov.harts || !ov.harts.ok || !Array.isArray(ov.harts.data))
				return null;
			for (var i = 0; i < ov.harts.data.length; i++) {
				if (ov.harts.data[i].hart === hart)
					return ov.harts.data[i];
			}
			return null;
		}

		function runSelfTest(st) {
			if (st.busy) return;
			confirmModal(
				_('Hart Self-Test'),
				_('Reset Hart %d and verify that its heartbeat advances?').format(st.hart),
				_('Run Test'),
				'primary',
				function () {
					setBusy(st, true);
					setCardMsg(st, _('Resetting hart for self-test'), '');
					callSafe(function () { return callResetHart(st.hart); }).then(function (res) {
						if (!res || !res.ok) {
							setBusy(st, false);
							setCardMsg(st, _('Self-test failed') + ': ' + (res && res.error ? res.error : _('no response')), 'err');
							return;
						}
						prevHartHb[st.hart] = null;
						hartUnchanged[st.hart] = 0;
						var tries = 0, prev = null, done = false, inFlight = false;
						setCardMsg(st, _('Waiting for heartbeat advance'), '');
						var timer = setInterval(function () {
							if (done || inFlight) return;
							inFlight = true;
							tries++;
							callSafe(callOverview).then(function (ov) {
								inFlight = false;
								if (done) return;
								var rec = findHart(ov, st.hart);
								var hb = (rec && rec.online === true && rec.clock_on !== false && isNum(rec.heartbeat))
									? rec.heartbeat : null;
								if (hb != null) {
									if (prev != null && hb !== prev) {
										done = true;
										clearInterval(timer);
										setBusy(st, false);
										setCardMsg(st, _('Self-test passed'), 'ok');
										refresh();
										return;
									}
									prev = hb;
								}
								if (tries >= 15) {
									done = true;
									clearInterval(timer);
									setBusy(st, false);
									setCardMsg(st, _('Self-test timed out after 15 s'), 'err');
									refresh();
								}
							});
						}, 1000);
					});
				}
			);
		}

		function buildCard(rec) {
			var st = {
				hart: rec.hart,
				selectDirty: false,
				busy: false,
				lastRec: null
			};

			st.rolePillSlot = E('span', {});
			st.stateRow = E('div', { 'class': 'ah-row', style: 'gap:6px' });
			st.utilVal = E('span', { 'class': 'ah-num', style: 'font-size:20px;font-weight:600;color:var(--ah-text)' }, '-');
			st.wdogStatus = E('span', {
				'class': 'ah-row',
				style: 'gap:5px;flex-wrap:nowrap;font-size:11px;font-weight:500;white-space:nowrap;cursor:help;color:var(--ah-text-3)'
			});
			st.sparkSlot = E('div', {});
			st.kvSlot = E('div', {});
			st.msg = E('div', { style: 'font-size:12px;display:none;overflow-wrap:anywhere' });

			st.select = E('select', { style: 'flex:1 1 auto;min-width:0' });
			for (var i = 0; i < ROLE_LABELS.length; i++) {
				if ((wifiProfile == null || wifiProfile === 0) && (i === 2 || i === 3 || i === 8))
					continue;
				st.select.appendChild(E('option', { value: String(i) }, ROLE_LABELS[i]));
			}
			st.select.addEventListener('change', function () {
				st.selectDirty = true;
				if (st.applyBtn)
					st.applyBtn.classList.add('ah-btn-primary');
			});

			st.applyBtn = ahui.button(_('Apply'), {
				small: true,
				onClick: function () {
					if (st.busy) return;
					var role = parseInt(st.select.value, 10);
					if (!(role >= 0 && role <= 11)) return;
					setBusy(st, true);
					setCardMsg(st, _('Applying role'), '');
					callSafe(function () { return callSetRole(st.hart, role); }).then(function (r) {
						setBusy(st, false);
						if (r && r.ok) {
							st.selectDirty = false;
							if (st.applyBtn)
								st.applyBtn.classList.remove('ah-btn-primary');
							setCardMsg(st, _('Role applied'), 'ok');
							refresh();
						} else {
							setCardMsg(st, (r && r.error) || _('Role change failed'), 'err');
						}
					});
				}
			});

			st.resetBtn = ahui.button(_('Reset'), {
				small: true,
				icon: 'refresh',
				onClick: function () {
					if (st.busy) return;
					confirmModal(
						_('Reset Hart %d').format(st.hart),
						_('Reset Hart %d now? Active offloaded sessions on this core will re-initialize.').format(st.hart),
						_('Reset'),
						'danger',
						function () {
							setBusy(st, true);
							setCardMsg(st, _('Resetting hart'), '');
							callSafe(function () { return callResetHart(st.hart); }).then(function (r) {
								setBusy(st, false);
								if (r && r.ok) {
									prevHartHb[st.hart] = null;
									hartUnchanged[st.hart] = 0;
									setCardMsg(st, _('Reset completed'), 'ok');
									refresh();
								} else {
									setCardMsg(st, (r && r.error) || _('Reset failed'), 'err');
								}
							});
						}
					);
				}
			});

			st.testBtn = ahui.button(_('Test'), {
				small: true,
				icon: 'activity',
				onClick: function () { runSelfTest(st); }
			});

			st.powerBtn = ahui.button(_('Power'), {
				small: true,
				icon: 'power',
				onClick: function () {
					if (st.busy || !st.lastRec || typeof st.lastRec.clock_on !== 'boolean') return;
					var on = st.lastRec.clock_on ? 0 : 1;
					var q = on ? _('Power on Hart %d now?').format(st.hart) : _('Power off Hart %d now?').format(st.hart);
					confirmModal(
						on ? _('Power On Hart %d').format(st.hart) : _('Power Off Hart %d').format(st.hart),
						q,
						on ? _('Power On') : _('Power Off'),
						on ? 'primary' : 'danger',
						function () {
							setBusy(st, true);
							setCardMsg(st, _('Applying power state'), '');
							callSafe(function () { return callSetPower(st.hart, on); }).then(function (r) {
								setBusy(st, false);
								if (r && r.ok) {
									setCardMsg(st, on ? _('Powered on') : _('Powered off'), 'ok');
									refresh();
								} else {
									setCardMsg(st, (r && r.error) || _('Power change failed'), 'err');
								}
							});
						}
					);
				}
			});

			st.root = E('section', { 'class': 'ah-card ah-card-compact' }, [
				E('div', { 'class': 'ah-card-head' }, [
					E('div', { 'class': 'ah-card-title-wrap' }, [
						E('span', { 'class': 'ah-card-icon' }, [ahui.icon('cpu', 15)]),
						E('h3', { 'class': 'ah-card-title ah-num' }, _('Hart') + ' ' + rec.hart)
					]),
					st.rolePillSlot
				]),
				st.stateRow,
				E('div', { 'class': 'ah-stack', style: 'gap:4px' }, [
					E('div', { 'class': 'ah-between', style: 'gap:6px' }, [
						E('span', { style: 'font-size:11px;color:var(--ah-text-3);text-transform:uppercase;letter-spacing:0.04em;white-space:nowrap' }, _('Core Load')),
						st.wdogStatus
					]),
					st.utilVal,
					st.sparkSlot
				]),
				st.kvSlot,
				E('div', { 'class': 'ah-row', style: 'flex-wrap:nowrap' }, [st.select, st.applyBtn]),
				E('div', { 'class': 'ah-row', style: 'gap:6px' }, [st.resetBtn, st.testBtn, st.powerBtn]),
				st.msg
			]);

			cards[rec.hart] = st;
			return st.root;
		}

		function updateCard(st, rec, meta) {
			st.lastRec = rec;
			var role = rec.role;
			var mt7996 = isMt7996Wfo(lastHw, wifiProfile);
			var roleText = (mt7996 && MT7996_HART_ROLES[rec.hart])
				? MT7996_HART_ROLES[rec.hart]
				: (role != null ? roleLabel(role) : _('Unknown'));
			dom.content(st.rolePillSlot, ahui.pill(roleText, (role > 0 || mt7996) ? 'accent' : ''));

			var statePills = [];
			if (typeof rec.online === 'boolean')
				statePills.push(ahui.pill(rec.online ? _('Online') : _('Offline'), rec.online ? 'ok' : 'err'));
			if (typeof rec.clock_on === 'boolean')
				statePills.push(ahui.pill(rec.clock_on ? _('Clock On') : _('Clock Off'), rec.clock_on ? 'ok' : ''));
			if (isHartWfoLocked(rec.hart) && isWfoPipelineActive(lastHw))
				statePills.push(ahui.pill(_('WFO Locked'), 'accent'));
			dom.content(st.stateRow, statePills);

			var isActive = rec.online === true && rec.clock_on !== false;
			var utilPct = meta ? meta.utilPct : readUtilPct(rec);
			var wdogState = meta ? meta.wdogState : 'off';
			var hb = isNum(rec.heartbeat) ? rec.heartbeat : null;

			if (!isActive) {
				st.utilVal.textContent = '—';
				st.utilVal.style.color = 'var(--ah-text-3)';
			} else if (utilPct != null) {
				st.utilVal.textContent = utilPct.toFixed(1) + '%';
				st.utilVal.style.color = 'var(--ah-text)';
			} else {
				st.utilVal.textContent = '-';
				st.utilVal.style.color = 'var(--ah-text-3)';
			}

			st.wdogStatus.setAttribute('title', _('Watchdog heartbeat: %s').format(hb != null ? ahui.fmtNum(hb) : '-'));
			if (wdogState === 'ok') {
				st.wdogStatus.style.color = 'var(--ah-ok)';
				dom.content(st.wdogStatus, [ahui.dot('ok'), document.createTextNode(_('Watchdog OK'))]);
			} else if (wdogState === 'stall') {
				st.wdogStatus.style.color = 'var(--ah-err)';
				dom.content(st.wdogStatus, [ahui.dot('err'), document.createTextNode(_('Watchdog Stalled'))]);
			} else {
				st.wdogStatus.style.color = 'var(--ah-text-3)';
				dom.content(st.wdogStatus, [ahui.dot(''), document.createTextNode(_('Stopped'))]);
			}

			var hist = hartUtilHistory[rec.hart];
			if (!Array.isArray(hist)) {
				hist = [];
				hartUtilHistory[rec.hart] = hist;
			}
			hist.push(utilPct != null ? utilPct : 0);
			if (hist.length > 18) hist.shift();
			var sparkPts = hist.length >= 2 ? hist : [hist[0], hist[0]];

			var strokeColor = wdogState === 'stall'
				? 'var(--ah-err)'
				: ((isActive && role > 0) ? 'var(--ah-accent)' : 'var(--ah-text-3)');
			dom.content(st.sparkSlot, ahui.sparkline(sparkPts, { color: strokeColor, height: 44, min: 0, max: 100 }));

			var mbox = isNum(rec.mailbox_timeouts) ? Math.round(rec.mailbox_timeouts) : null;
			var faults = isNum(rec.faults) ? Math.round(rec.faults) : null;
			var kvRows = [
				[_('Faults'), faults != null ? String(faults) : '-', 'ah-num'],
				[_('App / State'), (rec.app || '-') + (rec.app_state ? (' / ' + rec.app_state) : ''), 'ah-mono']
			];
			if (mbox != null)
				kvRows.unshift([_('Mailbox Timeouts'), String(mbox), 'ah-num']);
			dom.content(st.kvSlot, ahui.kvList(kvRows));

			if (!st.selectDirty && role != null)
				st.select.value = String(role);

			var wfoLocked = isHartWfoLocked(rec.hart) && isWfoPipelineActive(lastHw);
			st.select.disabled = st.busy || wfoLocked;
			st.applyBtn.disabled = st.busy || wfoLocked;
			st.resetBtn.disabled = st.busy || rec.hart === 0;
			st.testBtn.disabled = st.busy || rec.hart === 0;
			if (wfoLocked) {
				st.select.setAttribute('title', _('Role locked while MT7996 WFO pipeline is active'));
			} else {
				st.select.removeAttribute('title');
			}

			var powerBlocked = typeof rec.clock_on !== 'boolean' ||
				(rec.clock_on === true && !isPowerOffSafe(rec.hart));
			var powerLabel = !rec.clock_on
				? _('On')
				: (isPowerOffSafe(rec.hart) ? _('Off') : _('Guarded'));
			dom.content(st.powerBtn, [
				ahui.icon('power', 13),
				document.createTextNode(powerLabel)
			]);
			st.powerBtn.disabled = st.busy || powerBlocked;
			if (rec.hart === 0) {
				st.powerBtn.setAttribute('title', _('Supervisor Hart 0 cannot be powered off'));
			} else if (rec.clock_on === true && !isPowerOffSafe(rec.hart)) {
				st.powerBtn.setAttribute('title', _('AN758x stepping cannot re-wake Harts 2..7 after hard power-off; set role to Off instead'));
			} else {
				st.powerBtn.removeAttribute('title');
			}
		}

		function ensureCards(list, hartMeta) {
			var ids = list.map(function (h) { return String(h.hart); });
			var key = ids.join(',') + '|' + String(wifiProfile) + '|' + String(isMt7996Wfo(lastHw, wifiProfile));
			if (key !== lastKey) {
				lastKey = key;
				cards = {};
				dom.content(grid, list.map(function (h) { return buildCard(h); }));
			}
			list.forEach(function (h) {
				if (cards[h.hart]) updateCard(cards[h.hart], h, hartMeta[h.hart]);
			});
		}

		function renderScheduler(sched, list) {
			if (!sched || typeof sched !== 'object' || Number(sched.online) !== 1) {
				dom.content(schedSlot, ahui.card(_('Cooperative Multi-Task Scheduler & Work-Stealing Pool'), [
					E('div', { 'class': 'ah-empty' }, _('OpenNPU scheduler interface unavailable (/proc/airoha_npu/sched).'))
				], {
					compact: true,
					icon: 'layers',
					subtitle: _('Dynamic load-aware RT/BG job dispatch and multi-role co-hosting across RV32 harts')
				}));
				return;
			}

			var isAuto = String(sched.mode || '') === 'auto' || Number(sched.mode_id) === 1;
			var wmask = parseMaskInt(sched.worker_mask);
			var amask = parseMaskInt(sched.active_workers);
			var hotThresh = isNum(sched.hot_thresh_x10) ? sched.hot_thresh_x10 : 650;
			var bgBudget = isNum(sched.bg_budget_us) ? sched.bg_budget_us : 500;

			var modeSwitch = ahui.toggleSwitch(isAuto, function (nextAuto) {
				if (schedBusy) return;
				schedBusy = true;
				showGlobalMsg(_('Updating OpenNPU scheduler policy...'), '');
				callSafe(function () {
					return callSetSched(nextAuto ? 'auto' : 'pinned', bgBudget, hotThresh, '');
				}).then(function (r) {
					schedBusy = false;
					if (r && r.ok) {
						showGlobalMsg(nextAuto ? _('Auto Work-Stealing Pool enabled') : _('Scheduler pinned to Hart 0'), 'ok');
						if (r.sched) lastSched = r.sched;
					} else {
						showGlobalMsg((r && r.error) || _('Scheduler update failed'), 'err');
					}
					refresh();
				});
			}, { disabled: schedBusy });

			function doPing(prio) {
				if (schedBusy) return;
				schedBusy = true;
				showGlobalMsg(_('Dispatching test %s job to OpenNPU work pool...').format(prio.toUpperCase()), '');
				callSafe(function () { return callSchedPing(prio); }).then(function (r) {
					schedBusy = false;
					if (r && r.ok && r.sched) {
						lastSched = r.sched;
						showGlobalMsg(_('Dispatched %s job -> Hart %s (%s µs)').format(
							String(r.sched.last_ping_prio || prio).toUpperCase(),
							String(r.sched.last_ping_hart != null ? r.sched.last_ping_hart : '-'),
							String(r.sched.last_ping_us != null ? r.sched.last_ping_us : 0)
						), 'ok');
					} else {
						showGlobalMsg((r && r.error) || _('Job dispatch failed'), 'err');
					}
					refresh();
				});
			}

			var pingDetail = Number(sched.last_ping_ran) === 1
				? ahui.pill(_('Last Ping: %s · Hart %s · %s µs').format(
					String(sched.last_ping_prio || 'rt').toUpperCase(),
					String(sched.last_ping_hart != null ? sched.last_ping_hart : '-'),
					String(sched.last_ping_us != null ? sched.last_ping_us : 0)
				), 'ok')
				: ahui.pill(_('No ping job yet'), '');

			var budgetSel = E('select', { style: 'width:auto;min-width:96px' }, [
				E('option', { value: '200', selected: bgBudget === 200 ? 'selected' : null }, '200 µs'),
				E('option', { value: '500', selected: bgBudget === 500 ? 'selected' : null }, '500 µs'),
				E('option', { value: '1000', selected: bgBudget === 1000 ? 'selected' : null }, '1000 µs'),
				E('option', { value: '2000', selected: bgBudget === 2000 ? 'selected' : null }, '2000 µs')
			]);
			if ([200, 500, 1000, 2000].indexOf(bgBudget) < 0)
				budgetSel.appendChild(E('option', { value: String(bgBudget), selected: 'selected' }, bgBudget + ' µs'));

			var hotSel = E('select', { style: 'width:auto;min-width:86px' }, [
				E('option', { value: '500', selected: hotThresh === 500 ? 'selected' : null }, '50%'),
				E('option', { value: '650', selected: hotThresh === 650 ? 'selected' : null }, '65%'),
				E('option', { value: '750', selected: hotThresh === 750 ? 'selected' : null }, '75%'),
				E('option', { value: '850', selected: hotThresh === 850 ? 'selected' : null }, '85%')
			]);
			if ([500, 650, 750, 850].indexOf(hotThresh) < 0)
				hotSel.appendChild(E('option', { value: String(hotThresh), selected: 'selected' }, (hotThresh / 10).toFixed(0) + '%'));

			var applyTuneBtn = ahui.button(_('Apply'), {
				small: true,
				kind: 'primary',
				disabled: schedBusy,
				onClick: function () {
					if (schedBusy) return;
					schedBusy = true;
					callSafe(function () {
						return callSetSched(isAuto ? 'auto' : 'pinned', parseInt(budgetSel.value, 10), parseInt(hotSel.value, 10), '');
					}).then(function (r) {
						schedBusy = false;
						if (r && r.ok)
							showGlobalMsg(_('Scheduler tuning applied'), 'ok');
						else
							showGlobalMsg((r && r.error) || _('Scheduler update failed'), 'err');
						refresh();
					});
				}
			});

			var hartCount = list.length || 8;
			var rows = [];
			for (var h = 0; h < hartCount; h++) {
				var rmask = sched['hart' + h + '_role_mask'];
				var hjobs = sched['hart' + h + '_jobs'];
				var hslices = sched['hart' + h + '_bg_slices'];
				var hbusy = sched['hart' + h + '_busy_x10'];
				var eligible = (wmask & (1 << h)) !== 0 && (amask & (1 << h)) !== 0;
				var statePill;
				if (h === 0)
					statePill = ahui.pill(_('Dispatcher'), 'accent');
				else if (!isAuto)
					statePill = ahui.pill(_('Pinned'), '');
				else if (!eligible)
					statePill = ahui.pill(_('Excluded'), '');
				else if (isNum(hbusy) && hbusy >= hotThresh)
					statePill = ahui.pill(_('Hot Skipped'), 'warn');
				else
					statePill = ahui.pill(_('Pool Ready'), 'ok');

				rows.push([
					'Hart ' + h,
					E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-2)' }, formatRoleMask(rmask)),
					isNum(hbusy) ? ((hbusy / 10).toFixed(1) + '%') : '-',
					fmtCount(hjobs),
					fmtCount(hslices),
					statePill
				]);
			}

			var ctrlBar = E('div', {
				'class': 'ah-between',
				style: 'flex-wrap:wrap;gap:10px;padding:10px 12px;border-radius:8px;background:var(--ah-elevated)'
			}, [
				E('div', { 'class': 'ah-row', style: 'gap:10px;flex-wrap:wrap' }, [
					E('span', { style: 'font-size:12.5px;font-weight:600;color:var(--ah-text)' }, _('Auto Work-Stealing Pool')),
					modeSwitch,
					ahui.pill(isAuto ? _('AUTO') : _('PINNED'), isAuto ? 'ok' : 'warn'),
					pingDetail
				]),
				E('div', { 'class': 'ah-row', style: 'gap:8px;flex-wrap:wrap' }, [
					E('span', { style: 'font-size:11.5px;color:var(--ah-text-3)' }, _('BG Slice')),
					budgetSel,
					E('span', { style: 'font-size:11.5px;color:var(--ah-text-3)' }, _('Hot Cutoff')),
					hotSel,
					applyTuneBtn,
					ahui.button(_('Ping RT Job'), { small: true, icon: 'activity', disabled: schedBusy, onClick: function () { doPing('rt'); } }),
					ahui.button(_('Ping BG Job'), { small: true, disabled: schedBusy, onClick: function () { doPing('bg'); } })
				])
			]);

			var summaryStrip = ahui.kpiGrid([
				ahui.kpiCard({
					label: _('Pooled Jobs Done'),
					value: fmtCount(sched.jobs_completed),
					icon: 'activity',
					sub: _('RT %s · Enqueued %s').format(fmtCount(sched.rt_jobs), fmtCount(sched.jobs_enqueued))
				}),
				ahui.kpiCard({
					label: _('Work-Stealing Offloads'),
					value: fmtCount(sched.jobs_stolen),
					icon: 'layers',
					sub: _('Last Worker: Hart %s').format(sched.last_worker_hart != null ? String(sched.last_worker_hart) : '-')
				}),
				ahui.kpiCard({
					label: _('BG Time-Slices'),
					value: fmtCount(sched.bg_slices),
					icon: 'cpu',
					sub: _('Budget %s µs · Pending %s').format(String(bgBudget), fmtCount(sched.bg_pending))
				}),
				ahui.kpiCard({
					label: _('Hot Hart Cutoff'),
					value: (hotThresh / 10).toFixed(0) + '%',
					icon: 'sliders',
					sub: _('Workers %s / Active %s').format(String(sched.worker_mask || '-'), String(sched.active_workers || '-'))
				})
			], 4);

			dom.content(schedSlot, ahui.card(_('Cooperative Multi-Task Scheduler & Work-Stealing Pool'), [
				ctrlBar,
				summaryStrip,
				ahui.table([
					{ label: _('Hart'), mono: true },
					{ label: _('Co-Hosted Roles') },
					{ label: _('Core Load'), numeric: true },
					{ label: _('Pooled Jobs'), numeric: true },
					{ label: _('BG Slices'), numeric: true },
					{ label: _('Pool Status') }
				], rows, { emptyText: _('No scheduler telemetry available.') })
			], {
				compact: true,
				icon: 'layers',
				subtitle: _('Lock-free SPSC RT/BG work queues in Main SRAM; automatically avoids overloaded harts')
			}));
		}

		function renderTcnEngine(tcn) {
			if (!tcn || typeof tcn !== 'object' || Number(tcn.enabled) !== 1) {
				dom.content(tcnSlot, ahui.card(_('OpenNPU Q16 1D-TCN Neural Engine'), [
					E('div', { 'class': 'ah-empty' }, _('OpenNPU 1D-TCN engine interface unavailable (/proc/airoha_npu/tcn).'))
				], {
					compact: true,
					icon: 'cpu',
					subtitle: _('Zero-FPU Q16/Q15 Multi-WAN congestion forecaster & background online SGD fine-tuning')
				}));
				return;
			}

			var tripped = Number(tcn.breaker_tripped) === 1;
			var maeVal = isNum(tcn.rolling_mae_milli) ? (tcn.rolling_mae_milli / 1000).toFixed(3) : '0.000';

			var stBadge, stDetail;
			if (tcnBusy) {
				stBadge = ahui.pill(_('Running'), 'warn');
				stDetail = _('Running OpenNPU Q16 1D-TCN self-test...');
			} else if (Number(tcn.selftest_ran) === 1) {
				var ok = Number(tcn.selftest_passed) === 1;
				stBadge = ahui.pill(ok ? _('PASS') : _('FAIL'), ok ? 'ok' : 'err');
				var idleR = isNum(tcn.selftest_idle_risk_milli) ? (tcn.selftest_idle_risk_milli / 1000).toFixed(3) : '-';
				var congR = isNum(tcn.selftest_cong_risk_milli) ? (tcn.selftest_cong_risk_milli / 1000).toFixed(3) : '-';
				stDetail = _('Idle Risk %s vs Congested %s · Infer Hart %s (%s µs) · BG Train Hart %s (+%s SGD)').format(
					idleR, congR,
					String(tcn.selftest_exec_hart != null ? tcn.selftest_exec_hart : '-'),
					String(tcn.selftest_infer_us != null ? tcn.selftest_infer_us : 0),
					String(tcn.selftest_train_hart != null ? tcn.selftest_train_hart : '-'),
					String(tcn.selftest_train_delta != null ? tcn.selftest_train_delta : 0)
				);
			} else {
				stBadge = ahui.pill(_('Not Run'), '');
				stDetail = _('Click Run 1D-TCN Self-Test to verify Q16 inference & BG SGD on idle worker harts.');
			}

			var runTcnTestBtn = ahui.button(tcnBusy ? _('Running') : _('Run 1D-TCN Self-Test'), {
				small: true,
				kind: 'primary',
				icon: 'activity',
				disabled: tcnBusy,
				onClick: function () {
					if (tcnBusy) return;
					tcnBusy = true;
					renderTcnEngine(lastTcn);
					callSafe(callTcnSelftest).then(function (r) {
						tcnBusy = false;
						if (r && r.ok && r.tcn) {
							lastTcn = r.tcn;
							showGlobalMsg(Number(r.tcn.selftest_passed) === 1
								? _('OpenNPU 1D-TCN self-test passed')
								: _('OpenNPU 1D-TCN self-test failed'),
								Number(r.tcn.selftest_passed) === 1 ? 'ok' : 'err');
						} else {
							showGlobalMsg((r && r.error) || _('OpenNPU 1D-TCN self-test failed'), 'err');
						}
						refresh();
					});
				}
			});

			var resetTcnBtn = ahui.button(_('Reset Weights'), {
				small: true,
				disabled: tcnBusy,
				onClick: function () {
					confirmModal(
						_('Reset 1D-TCN Weights'),
						_('Restore the 362 pretrained Q16 base weights and clear the 512-sample SRAM training ring?'),
						_('Reset'),
						'danger',
						function () {
							tcnBusy = true;
							callSafe(callTcnReset).then(function (r) {
								tcnBusy = false;
								if (r && r.ok)
									showGlobalMsg(_('1D-TCN weights restored to pretrained baseline'), 'ok');
								else
									showGlobalMsg((r && r.error) || _('1D-TCN reset failed'), 'err');
								refresh();
							});
						}
					);
				}
			});

			var tcnBar = E('div', {
				'class': 'ah-between',
				style: 'flex-wrap:wrap;gap:10px;padding:10px 12px;border-radius:8px;background:var(--ah-elevated)'
			}, [
				E('div', { style: 'min-width:0;flex:1 1 260px;display:flex;flex-direction:column;gap:4px' }, [
					E('div', { 'class': 'ah-row', style: 'gap:8px;flex-wrap:wrap' }, [
						ahui.pill(_('RV32 Q16 Active'), 'ok'),
						ahui.pill((tcn.params || 362) + ' params · 1.4 KB', 'accent'),
						tripped
							? ahui.pill(_('CBF Fallback'), 'warn')
							: ahui.pill(_('CBF Shield Active'), 'ok'),
						stBadge
					]),
					E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-2);overflow-wrap:anywhere' }, stDetail)
				]),
				E('div', { 'class': 'ah-row', style: 'gap:8px' }, [runTcnTestBtn, resetTcnBtn])
			]);

			var tcnKpis = ahui.kpiGrid([
				ahui.kpiCard({
					label: _('NPU Inferences'),
					value: fmtCount(tcn.inferences),
					icon: 'activity',
					sub: _('Last: Hart %s · %s µs').format(
						String(tcn.last_exec_hart != null ? tcn.last_exec_hart : '-'),
						String(tcn.last_infer_us != null ? tcn.last_infer_us : 0)
					)
				}),
				ahui.kpiCard({
					label: _('BG Online SGD Steps'),
					value: fmtCount(tcn.train_steps),
					icon: 'cpu',
					sub: _('Batches %s · Last Hart %s (%s µs)').format(
						fmtCount(tcn.train_batches),
						String(tcn.last_train_hart != null ? tcn.last_train_hart : '-'),
						String(tcn.last_train_slice_us != null ? tcn.last_train_slice_us : 0)
					)
				}),
				ahui.kpiCard({
					label: _('SRAM Sample Ring'),
					value: fmtCount(tcn.ring_count),
					unit: '/ ' + String(tcn.ring_cap || 512),
					icon: 'server',
					sub: _('Weight Bank %s · Pending %s').format(
						String(tcn.active_w_bank != null ? tcn.active_w_bank : 0),
						fmtCount(tcn.pending_train_steps)
					)
				}),
				ahui.kpiCard({
					label: _('Rolling MAE'),
					value: maeVal,
					icon: 'sliders',
					sub: _('Observations %s · Trip > 0.280').format(fmtCount(tcn.mae_count))
				})
			], 4);

			dom.content(tcnSlot, ahui.card(_('OpenNPU Q16 1D-TCN Neural Engine'), [
				tcnBar,
				tcnKpis
			], {
				compact: true,
				icon: 'cpu',
				subtitle: _('Zero-fork Multi-WAN congestion forecasting & background double-buffered SGD on idle RV32 harts')
			}));
		}

		function runDpiSelftest() {
			if (selftestBusy) return;
			selftestBusy = true;
			renderAppStats(lastAppStats, lastDpiOffload);
			callSafe(callDpiSelftest).then(function (r) {
				selftestBusy = false;
				if (!r || !r.ok) {
					selftestOutcome = {
						tone: 'err',
						label: _('FAIL'),
						detail: (r && r.error) ? r.error : (r && r.__rpcError ? r.__rpcError : _('Self-test trigger failed'))
					};
					if (r && r.dpi_offload !== undefined)
						lastDpiOffload = r.dpi_offload;
				} else {
					lastDpiOffload = r.dpi_offload != null ? r.dpi_offload : lastDpiOffload;
					var cls = classifyDpiSelftest(r.dpi_offload);
					selftestOutcome = {
						tone: cls ? cls.tone : '',
						label: cls ? cls.label : _('Not Run'),
						detail: formatDpiOffloadDetail(r.dpi_offload) || _('DPI self-test completed')
					};
				}
				renderAppStats(lastAppStats, lastDpiOffload);
			});
		}

		function renderAppStats(apps, dpiOffload) {
			var list = Array.isArray(apps) ? apps : [];
			var rows = list.map(function (a) {
				var stPill;
				if (a.state === 1)
					stPill = ahui.pill(_('Active'), 'ok');
				else if (a.state === 0)
					stPill = ahui.pill(_('Idle'), '');
				else if (a.state != null)
					stPill = ahui.pill(_('State %s').format(String(a.state)), 'warn');
				else
					stPill = '-';

				var rText = a.role != null ? roleLabel(a.role) : (a.role_name || a.app || '-');
				return [
					a.hart != null ? ('Hart ' + a.hart) : '-',
					rText,
					stPill,
					fmtCount(a.processed),
					fmtCount(a.secondary),
					fmtCount(a.drops),
					E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-2);overflow-wrap:anywhere' }, formatAppDetail(a))
				];
			});

			var selftestBadge = null;
			var selftestDetail = '';
			if (selftestBusy) {
				selftestBadge = ahui.pill(_('Running'), 'warn');
				selftestDetail = _('Running DPI self-test...');
			} else if (selftestOutcome) {
				selftestBadge = ahui.pill(selftestOutcome.label, selftestOutcome.tone);
				selftestDetail = selftestOutcome.detail;
			} else if (dpiOffload && typeof dpiOffload === 'object') {
				var passive = classifyDpiSelftest(dpiOffload);
				selftestBadge = passive
					? ahui.pill(passive.label, passive.tone)
					: ahui.pill(_('Not Run'), '');
				selftestDetail = formatDpiOffloadDetail(dpiOffload);
			} else {
				selftestBadge = ahui.pill(_('OFFLINE'), '');
				selftestDetail = _('DPI offload proc interface not detected (/proc/airoha_dpi/npu_offload).');
			}

			var selftestBtn = ahui.button(selftestBusy ? _('Running DPI self-test...') : _('Run DPI Self-Test'), {
				small: true,
				icon: 'activity',
				disabled: selftestBusy,
				onClick: runDpiSelftest
			});

			var selftestBar = E('div', {
				'class': 'ah-between',
				style: 'flex-wrap:wrap;gap:10px;padding:10px 12px;border-radius:8px;background:var(--ah-elevated);margin-top:10px'
			}, [
				E('div', { style: 'min-width:0;flex:1 1 260px;display:flex;flex-direction:column;gap:4px' }, [
					E('div', { 'class': 'ah-row', style: 'gap:8px;flex-wrap:wrap' }, [
						E('span', { style: 'font-size:12.5px;font-weight:600;color:var(--ah-text)' }, _('DPI Offload Self-Test')),
						selftestBadge
					]),
					selftestDetail ? E('span', { 'class': 'ah-mono', style: 'font-size:11.5px;color:var(--ah-text-2);overflow-wrap:anywhere' }, selftestDetail) : ''
				]),
				selftestBtn
			]);

			dom.content(appStatsSlot, ahui.card(_('RV32 Micro-App Live Counters'), [
				ahui.table([
					{ label: _('Hart'), mono: true },
					{ label: _('Role') },
					{ label: _('Status') },
					{ label: _('Processed'), numeric: true },
					{ label: _('Secondary'), numeric: true },
					{ label: _('Drops / Errors'), numeric: true },
					{ label: _('Live Detail') }
				], rows, { emptyText: _('No RV32 micro-app counters reported.') }),
				selftestBar
			], {
				compact: true,
				icon: 'activity',
				subtitle: _('Live per-hart offload telemetry from airoha-soc-ctl npu app-stats')
			}));
		}

		function renderDiagnostics(res, list) {
			var hasPerHartMbox = list.some(function (h) { return isNum(h.mailbox_timeouts); });
			var rows = list.map(function (h) {
				var u = readUtilPct(h);
				var row = [
					'Hart ' + h.hart,
					roleLabel(h.role),
					ahui.pill(h.online ? _('Online') : _('Offline'), h.online ? 'ok' : 'err'),
					u != null ? (u.toFixed(1) + '%') : '—',
					isNum(h.heartbeat) ? ahui.fmtNum(h.heartbeat) : '-'
				];
				if (hasPerHartMbox)
					row.push(isNum(h.mailbox_timeouts) ? String(Math.round(h.mailbox_timeouts)) : '-');
				row.push(isNum(h.faults) ? String(Math.round(h.faults)) : '-');
				return row;
			});
			var cols = [
				{ label: _('Hart'), mono: true },
				{ label: _('Role') },
				{ label: _('State') },
				{ label: _('Core Load'), numeric: true },
				{ label: _('Heartbeat'), numeric: true }
			];
			if (hasPerHartMbox)
				cols.push({ label: _('Timeouts'), numeric: true });
			cols.push({ label: _('Faults'), numeric: true });

			dom.content(diagSlot, ahui.fold(_('OpenNPU Mailbox & Diagnostic Telemetry'), 'npu_diag', [
				E('div', { 'class': 'ah-stack' }, [
					ahui.table(cols, rows, { emptyText: _('No hart records were reported.') }),
					E('pre', {
						'class': 'ah-mono',
						style: 'margin:0;max-height:260px;overflow:auto;font-size:12px;line-height:1.45;background:var(--ah-elevated);padding:12px;border-radius:8px;color:var(--ah-text-2)'
					}, JSON.stringify(res, null, 2))
				])
			], { icon: 'terminal', defaultOpen: false }));
		}

		function apply(res) {
			if (!res || res.__rpcError) {
				renderHeader(0, 0);
				dom.content(alertSlot, ahui.notice(boxErrorText(res), 'err'));
				return;
			}

			lastRes = res;
			if (!res.cli) {
				lastCaps = null;
				lastMagic = null;
				prevHartHb = {};
				hartUnchanged = {};
				hartUtilHistory = {};
				renderHeader(0, 0);
				dom.content(alertSlot, ahui.notice(_('SoC control CLI (airoha-soc-ctl) is not installed. NPU telemetry and controls are unavailable.'), 'warn'));
				dom.content(topoSlot, '');
				dom.content(kpiSlot, '');
				dom.content(wfoSlot, '');
				dom.content(featSlot, '');
				dom.content(grid, '');
				dom.content(schedSlot, '');
				dom.content(tcnSlot, '');
				dom.content(appStatsSlot, '');
				dom.content(diagSlot, '');
				return;
			}

			dom.content(alertSlot, '');
			wifiProfile = (res.wifi_profile == null) ? null : res.wifi_profile;
			lastCaps = (res.caps && res.caps.ok) ? res.caps.data : null;
			lastMagic = isNum(res.ready_magic) ? res.ready_magic : null;
			lastAppStats = Array.isArray(res.app_stats) ? res.app_stats : [];
			lastDpiOffload = (res.dpi_offload && typeof res.dpi_offload === 'object') ? res.dpi_offload : null;
			lastHw = (res.hw && typeof res.hw === 'object') ? res.hw : null;
			lastSched = (res.sched && typeof res.sched === 'object') ? res.sched : null;
			lastTcn = (res.tcn && typeof res.tcn === 'object') ? res.tcn : null;
			var magicOk = isNum(lastMagic) && lastMagic === READY_MAGIC;

			var list = (res.harts && res.harts.ok && Array.isArray(res.harts.data)) ? res.harts.data : [];
			lastHarts = list;
			var onlineCount = 0;
			var activeClockCount = 0;
			var wdogOkCount = 0;
			var utilSum = 0;
			var utilCount = 0;
			var hartMeta = {};
			var fwBytes = (isNum(res.firmware_bytes) && res.firmware_bytes > 0) ? res.firmware_bytes : null;
			var sumMbox = 0;
			var sawMbox = false;

			list.forEach(function (h) {
				var isActive = h.online === true && h.clock_on !== false;
				if (h.online === true) onlineCount++;
				if (isActive) activeClockCount++;

				var wdogState = updateWatchdog(h);
				if (wdogState === 'ok') wdogOkCount++;

				var utilPct = readUtilPct(h);
				if (utilPct != null) {
					utilSum += utilPct;
					utilCount++;
				}
				hartMeta[h.hart] = { wdogState: wdogState, utilPct: utilPct };

				if (isNum(h.mailbox_timeouts)) {
					sumMbox += Math.round(h.mailbox_timeouts);
					sawMbox = true;
				}
				if (fwBytes == null && isNum(h.firmware_bytes) && h.firmware_bytes > 0)
					fwBytes = h.firmware_bytes;
			});

			var totalTimeouts = null;
			if (isNum(res.mailbox_timeouts))
				totalTimeouts = Math.max(0, Math.round(res.mailbox_timeouts));
			else if (sawMbox)
				totalTimeouts = Math.max(0, sumMbox);
			else if (res.has_npu && magicOk)
				totalTimeouts = 0;

			var avgUtilText = utilCount > 0 ? ((utilSum / utilCount).toFixed(1) + '%') : '-';
			var totalSlots = (lastCaps && isNum(lastCaps.harts) && lastCaps.harts > 0) ? lastCaps.harts : (list.length || 8);
			var wdogDenom = activeClockCount > 0 ? activeClockCount : totalSlots;

			renderHeader(onlineCount, totalSlots);
			renderTopology(onlineCount, totalSlots, avgUtilText, totalTimeouts);

			var sramKb = (lastHw && isNum(lastHw.sram_total_kb) && lastHw.sram_total_kb > 0)
				? Math.round(lastHw.sram_total_kb) : null;
			var l2cKb = (lastHw && isNum(lastHw.l2c_sram_kb) && lastHw.l2c_sram_kb > 0)
				? Math.round(lastHw.l2c_sram_kb) : 0;
			var mhzVal = (lastHw && isNum(lastHw.cpu_mhz) && lastHw.cpu_mhz > 0)
				? Math.round(lastHw.cpu_mhz) : null;
			var dualAbi = lastHw && Number(lastHw.cap_dual_abi) === 1;
			var fwSub = magicOk
				? (dualAbi ? _('Magic 0x4F4E5055 · Dual-ABI') : _('Magic 0x4F4E5055 verified'))
				: _('Awaiting ready magic');

			dom.content(kpiSlot, ahui.kpiGrid([
				ahui.kpiCard({
					label: _('Online Harts'),
					value: onlineCount,
					unit: '/ ' + totalSlots,
					icon: 'cpu',
					sub: mhzVal != null
						? _('%d MHz PLL · Active RV32 cores').format(mhzVal)
						: _('Active RV32 coprocessor cores')
				}),
				ahui.kpiCard({
					label: _('Clean-Room Firmware'),
					value: fwBytes != null ? ahui.fmtBytes(fwBytes) : '-',
					icon: 'layers',
					sub: fwSub
				}),
				ahui.kpiCard({
					label: sramKb != null ? _('On-Chip SRAM') : _('Mailbox Slot Pool'),
					value: sramKb != null ? (sramKb + ' KiB') : '256 × 256',
					icon: 'server',
					sub: sramKb != null
						? _('%s · 256×256 Mbox (TO %s)').format(
							l2cKb > 0 ? _('L2C %dK').format(l2cKb) : _('Main+DSRAM'),
							totalTimeouts != null ? ahui.fmtNum(totalTimeouts) : '-'
						)
						: (_('Timeouts') + ': ' + (totalTimeouts != null ? ahui.fmtNum(totalTimeouts) : '-'))
				}),
				ahui.kpiCard({
					label: _('Cluster Load'),
					value: avgUtilText,
					icon: 'activity',
					sub: _('%d/%d watchdogs active').format(wdogOkCount, wdogDenom)
				})
			], 4));

			renderWfoPanel(lastHw);
			renderFeatureStrip(list);
			renderScheduler(lastSched, list);
			renderTcnEngine(lastTcn);
			renderAppStats(lastAppStats, lastDpiOffload);
			renderDiagnostics(res, list);

			if (res.has_npu === false) {
				dom.content(alertSlot, ahui.notice(_('NPU harts are disabled on this board profile. Forwarding runs in standalone PPE mode.'), ''));
				dom.content(grid, '');
				lastKey = '';
				cards = {};
				prevHartHb = {};
				hartUnchanged = {};
				hartUtilHistory = {};
				return;
			}

			if (res.harts && res.harts.ok) {
				if (list.length > 0) {
					ensureCards(list, hartMeta);
				} else {
					dom.content(grid, E('div', { 'class': 'ah-empty' }, _('No hart records were reported.')));
					lastKey = '';
					cards = {};
				}
			} else {
				dom.content(alertSlot, ahui.notice(_('NPU status is unavailable') + ': ' + boxErrorText(res.harts), 'err'));
			}
		}

		var NPU_CACHE_KEY = 'ah_npu_ov_v1';
		var refreshInFlight = null;

		function refresh() {
			if (refreshInFlight)
				return refreshInFlight;
			refreshInFlight = callSafe(callOverview).then(function (res) {
				if (res && !res.__rpcError)
					ahui.cacheSet(NPU_CACHE_KEY, res);
				apply(res);
			}).finally(function () {
				refreshInFlight = null;
			});
			return refreshInFlight;
		}

		renderHeader(0, 8);
		var cachedNpu = ahui.cacheGet(NPU_CACHE_KEY, 300000);
		if (cachedNpu) {
			try { apply(cachedNpu); } catch (e) {}
		}
		refresh();
		poll.add(function () {
			if (typeof document !== 'undefined' && document.hidden)
				return;
			return refresh();
		}, 3);
		ahui.onVisible(function () { refresh(); });

		return ahui.page([
			headerSlot,
			alertSlot,
			msgSlot,
			topoSlot,
			kpiSlot,
			wfoSlot,
			featSlot,
			grid,
			schedSlot,
			tcnSlot,
			appStatsSlot,
			diagSlot
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
