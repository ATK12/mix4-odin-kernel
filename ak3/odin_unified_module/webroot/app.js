/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Project Odin — Bento WebUI logic (Stage 3 Batch 1, #05)
 *
 * Design rules enforced here:
 *   - no framework, no network, no inline eval
 *   - exactly one timer (2.5 s), cleared the moment the page goes hidden
 *   - DOM is never rebuilt: only textContent of existing nodes is touched
 *   - the only animated property is the segmented thumb's transform
 *
 * ksu bridge: KernelSU's WebUI exposes
 *     window.ksu.exec(command, options, callbackName)
 * where `callbackName` is a global function invoked as
 *     window[callbackName](errno, stdout, stderr)
 * The callback handle is deleted as soon as it fires.  Older or different
 * builds may instead return a string or a Promise, so both shapes are
 * accepted as fallbacks.
 */
(function () {
  'use strict';

  var CLI  = '/data/adb/modules/odin_unified/bin/odin_cli';
  var TICK = 2500;
  var CALL_TIMEOUT = 6000;

  var timer = null;
  var busy  = false;
  var cbSeq = 0;           /* ksu callback ids */
  var errUntil = 0;        /* hold transient error banner across refresh */
  var pendingSeg = 0;      /* in-flight seg mutations; stops poll reverting #seg */
  var refreshSeq = 0;      /* poll generation; stale polls are dropped */

  /* Shadow state: synced from render() while the queue is idle and updated
   * optimistically by every serialized mutation, so rapid clicks compose
   * against the newest value instead of a stale status payload. */
  var curClamps = 0, curWake = 0, curCharge = 100, curWatt = 67;
  var curCfgBad = 0, curBypass = 0, curAutoBypass = 0;
  var clampsReady = false;
  var maintBusy = false;
  var ttlPrefilled = false, designPrefilled = false;
  var curChem = 0, curCustom = 0, chemDirty = false;
  var curGc = 0;
  var vkSel = 0, vkDirty = false, dexBusy = false;
  var curApex = 0, apexBusy = false;

  /* Single serial queue for every mutation. */
  var qChain = Promise.resolve();
  var qDepth = 0;

  function enqueue(fn) {
    qDepth++;
    var p = qChain.then(fn);
    qChain = p.then(function () { qDepth--; }, function () { qDepth--; });
    return p;
  }

  function $(id) { return document.getElementById(id); }

  function showOk(txt) {
    errUntil = 0;
    var dot = $('dot');
    if (dot) { dot.className = 'dot ok'; }
    setTxt('msg', txt || '');
    setTxt('beat', txt || '');
  }

  function showErr(txt) {
    errUntil = Date.now() + 5000;
    var dot = $('dot');
    if (dot) { dot.className = 'dot bad'; }
    setTxt('msg', txt || '');
    setTxt('beat', txt || '');
  }

  /* ---------------- ksu bridge ---------------- */
  /* KernelSU's WebUI standard form is
   *     ksu.exec(command, options, callbackName)
   * with window[callbackName](errno, stdout, stderr) invoked later.  Some
   * builds instead return a Promise, and older ones return a string.
   *
   * exec() always resolves to { ok, errno, out }; a missing bridge, a throw,
   * a reject or a timeout resolves to { ok:false, errno:-1, out:'' }.
   */
  function exec(command, timeoutMs) {
    var ksu = window.ksu;
    var ms = (typeof timeoutMs === 'number' && timeoutMs > 0) ? timeoutMs : CALL_TIMEOUT;
    if (!ksu || typeof ksu.exec !== 'function') {
      return Promise.resolve({ ok: false, errno: -1, out: '' });
    }

    return new Promise(function (resolve) {
      var name = '__odinCb' + (++cbSeq) + '_' + (Date.now() % 100000);
      var done = false;

      function cleanup() {
        try { delete window[name]; } catch (e) { window[name] = undefined; }
      }

      function settle(errno, stdout) {
        if (done) { return; }
        done = true;
        clearTimeout(to);
        cleanup();
        var e = (typeof errno === 'number') ? errno : -1;
        resolve({ ok: e === 0, errno: e, out: (typeof stdout === 'string') ? stdout : '' });
      }

      var to = setTimeout(function () { settle(-1, ''); }, ms);

      window[name] = function (errno, stdout) { settle(errno, stdout); };

      var ret;
      try {
        ret = ksu.exec(command, '{}', name);
      } catch (e) {
        settle(-1, '');
        return;
      }

      /* Promise-returning build. */
      if (ret && typeof ret.then === 'function') {
        ret.then(function (r) {
          if (typeof r === 'string') { settle(0, r); return; }
          if (r && typeof r.errno === 'number') {
            settle(r.errno, (typeof r.stdout === 'string') ? r.stdout
                              : ((typeof r.out === 'string') ? r.out : ''));
            return;
          }
          if (r && typeof r.out === 'string') { settle(0, r.out); return; }
          if (r && typeof r.stdout === 'string') { settle(0, r.stdout); return; }
          if (r && typeof r.result === 'string') { settle(0, r.result); return; }
          settle(-1, '');
        }, function () { settle(-1, ''); });
        return;
      }

      /* String-returning build: a non-empty string is the result. */
      if (typeof ret === 'string' && ret.length > 0) {
        settle(0, ret);
        return;
      }

      /* Otherwise wait for the callback; the timeout covers a no-op build. */
    });
  }

  function runCli(args, timeoutMs) {
    return exec(CLI + ' ' + args, timeoutMs);
  }

  /* Pure framework settings (no kernel nodes, no fork from odin_cli):
   * profile 0 -> 0.5x, profile 1 -> 0.75x, profile 2 -> 1.0x. */
  function applyAnimScales(p) {
    var v = (p === 0) ? '0.5' : ((p === 1) ? '0.75' : '1.0');
    return exec('/system/bin/settings put global window_animation_scale ' + v +
                '; /system/bin/settings put global transition_animation_scale ' + v +
                '; /system/bin/settings put global animator_duration_scale ' + v, 8000);
  }

  function parse(out) {
    if (!out) { return null; }
    var a = out.indexOf('{');
    var b = out.lastIndexOf('}');
    if (a < 0 || b <= a) { return null; }
    try { return JSON.parse(out.slice(a, b + 1)); } catch (e) { return null; }
  }

  function errNum(r, res) {
    if (r && isNum(r.err)) { return r.err; }
    return res ? res.errno : -1;
  }

  /* ---------------- formatters ---------------- */
  function isNum(v) { return typeof v === 'number' && isFinite(v); }

  function fKHz(v) { return isNum(v) ? (v / 1000).toFixed(0) + ' MHz' : '–'; }
  function fHz(v)  { return isNum(v) ? (v / 1000000).toFixed(0) + ' MHz' : '–'; }
  function fTmc(v) { return isNum(v) ? (v / 1000).toFixed(1) + ' °C' : '–'; }
  function fPct(v) { return isNum(v) ? v.toFixed(0) + '%' : '–'; }
  function fMv(v)  { return isNum(v) ? (v / 1000).toFixed(0) + ' mV' : '–'; }
  function fMa(v)  { return isNum(v) ? (v / 1000).toFixed(0) + ' mA' : '–'; }
  function fMohm(v){ return isNum(v) ? v.toFixed(0) + ' mΩ' : '–'; }
  function fMah(v) { return isNum(v) ? v.toFixed(0) + ' mAh' : '–'; }
  function fMs(v)  { return isNum(v) ? v.toFixed(0) + ' ms' : '–'; }
  function fHex(v) { return isNum(v) ? '0x' + v.toString(16).toUpperCase() : '–'; }
  function fComma(v) {
    if (!isNum(v)) { return '0'; }
    var s = String(Math.round(v)), out = '';
    for (var i = 0; i < s.length; i++) {
      if (i > 0 && ((s.length - i) % 3) === 0) { out += ','; }
      out += s.charAt(i);
    }
    return out;
  }

  function fUfs(a, b) {
    if (!isNum(a) && !isNum(b)) { return '–'; }
    var l = isNum(a) ? 'A' + a.toFixed(0) : 'A–';
    var r = isNum(b) ? 'B' + b.toFixed(0) : 'B–';
    return l + ' / ' + r;
  }

  function setTxt(id, txt) {
    var el = $(id);
    if (el && el.textContent !== txt) { el.textContent = txt; }
  }

  /* Apply a state class while keeping any non-state classes intact. */
  function setState(id, cls) {
    var el = $(id);
    if (!el) { return; }
    el.classList.remove('ok', 'warn', 'bad');
    if (cls) { el.classList.add(cls); }
  }

  /* ---------------- painting ---------------- */
  function paintProfile(p) {
    var n = (isNum(p) && p >= 0 && p <= 2) ? p : 1;
    var thumb = $('thumb');
    if (thumb) { thumb.style.transform = 'translateX(' + (n * 100) + '%)'; }
    var btns = document.querySelectorAll('#seg button');
    for (var i = 0; i < btns.length; i++) {
      var on = (i === n);
      btns[i].classList.toggle('on', on);
      btns[i].setAttribute('aria-selected', on ? 'true' : 'false');
    }
  }

  function paintTab(t) {
    var tabs = document.querySelectorAll('#tabs button');
    var panels = document.querySelectorAll('.panel');
    for (var i = 0; i < tabs.length; i++) {
      var on = (i === t);
      tabs[i].classList.toggle('on', on);
      tabs[i].setAttribute('aria-selected', on ? 'true' : 'false');
    }
    for (var j = 0; j < panels.length; j++) {
      panels[j].classList.toggle('on', j === t);
    }
  }

  function render(s) {
    var ok = !!(s && s.ok === true);
    var holdErr = errUntil > Date.now();
    var dot = $('dot');
    if (dot && !holdErr) { dot.className = 'dot ' + (ok ? 'ok' : 'bad'); }
    if (!ok) { return; }

    if (qDepth === 0) {
      if (isNum(s.clamps)) { curClamps = s.clamps & 0x3f; clampsReady = true; }
      curCfgBad = (s.cfg_bad === 1 || s.cfg_bad === true) ? 1 : 0;
      if (isNum(s.bypass)) { curBypass = s.bypass ? 1 : 0; }
      if (isNum(s.wakelock_ctl)) { curWake = s.wakelock_ctl; }
      if (isNum(s.charge)) { curCharge = s.charge; }
      if (isNum(s.watt)) { curWatt = s.watt; }
      if (isNum(s.f2fs_gc)) { curGc = s.f2fs_gc; }
      if (isNum(s.batt_custom)) { curCustom = s.batt_custom; }
      if (isNum(s.auto_bypass)) { curAutoBypass = s.auto_bypass ? 1 : 0; }
      if (isNum(s.apex_active)) { curApex = s.apex_active ? 1 : 0; }
      if (!chemDirty && isNum(s.chem_profile)) { curChem = s.chem_profile; }
    }

    /* Prefill the numeric inputs once from the first live status, before
     * the user has had a chance to edit them. */
    if (!ttlPrefilled) {
      var ti = $('ttlIn');
      if (ti && isNum(s.ttl_ms)) { ti.value = String(s.ttl_ms); ttlPrefilled = true; }
    }
    if (!designPrefilled) {
      var di = $('designIn');
      if (di && isNum(s.design_mah)) { di.value = String(s.design_mah); designPrefilled = true; }
    }

    if (!pendingSeg) { paintProfile(s.profile); }

    /* Hero quick row — 结温 is the SoC/CPU junction temperature. */
    setTxt('qTherm', fTmc(s.tz_cpu_mc));
    setTxt('qBatt', fPct(s.batt_cap));
    setTxt('qDcir', fMohm(s.dcir_mohm));
    setTxt('qUfs', fUfs(s.ufs_life_a, s.ufs_life_b));

    /* 结温 thresholds: warn >= 70 °C, danger >= 85 °C */
    if (isNum(s.tz_cpu_mc) && s.tz_cpu_mc >= 85000) {
      setState('qTherm', 'bad');
    } else if (isNum(s.tz_cpu_mc) && s.tz_cpu_mc >= 70000) {
      setState('qTherm', 'warn');
    } else {
      setState('qTherm', '');
    }

    /* performance panel */
    setTxt('cpu0', fKHz(s.cpu0_khz));
    setTxt('cpu4', fKHz(s.cpu4_khz));
    setTxt('cpu7', fKHz(s.cpu7_khz));
    setTxt('gpu', fHz(s.gpu_hz));
    setTxt('clamps', fHex(s.clamps));
    /* Kernel temperature policy: batt_temp_mc is the live battery reading.
     * A real 0.0 °C reading is legitimate (tz_batt_mc reports 0 as well); the
     * 43 °C lock placeholder is only for the pre-telemetry window. */
    setTxt('thermMc', (isNum(s.batt_temp_mc) &&
      (s.batt_temp_mc !== 0 || (isNum(s.tz_batt_mc) && s.tz_batt_mc === 0)))
      ? fTmc(s.batt_temp_mc) : '–');
    /* wakelock filter state (ABI field wakelock_ctl, 0=off 1=active) */
    setTxt('wakelock', isNum(s.wakelock_ctl)
      ? (s.wakelock_ctl ? '滤除中' : '关') : '–');
    setTxt('wakelock2', isNum(s.wakelock_ctl)
      ? (s.wakelock_ctl ? '滤除中' : '关') : '–');
    setTxt('cfgBad2', curCfgBad === 1 ? '已熔断降级（顶部可一键清除）' : '正常');

    /* power panel */
    setTxt('bypass', isNum(s.bypass) ? (s.bypass ? '真旁路·停充保供' : '关') : '–');
    setTxt('charge', fPct(s.charge));
    setTxt('watt', isNum(s.watt) ? s.watt + ' W' : '–');
    setTxt('battUv', fMv(s.batt_uv));
    setTxt('battUa', fMa(s.batt_ua));
    setTxt('battCap', fPct(s.batt_cap));
    setTxt('fcc', fMah(s.fcc_mah));
    setTxt('dcir', fMohm(s.dcir_mohm));
    setTxt('ttl', fMs(s.ttl_ms));
    setTxt('designMah', isNum(s.design_mah) ?
      (s.design_mah > 0 ? s.design_mah + ' mAh' : '原厂') : '–');
    /* Stage C.1: '已学成' is driven by the persistent cal_ready state
     * (mode==1 && fcc>=MIN), NOT by the one-shot learn_done edge, so it no
     * longer flickers back to 未完成 on the next poll. */
    setTxt('learnDone', (s.cal_ready === 1 || s.cal_ready === true ||
                          (typeof s.cal_ready === 'undefined' && s.learn_done))
                         ? '已学成' : '未完成');
    if ($('autoBypassBtn')) {
      $('autoBypassBtn').classList.toggle('on', curAutoBypass === 1);
    }

    /* 电池温度：ABI 字段 batt_temp_mc（未初始化时回退 thermal zone） */
    var liveBattMc = (isNum(s.batt_temp_mc) &&
      (s.batt_temp_mc !== 0 || (isNum(s.tz_batt_mc) && s.tz_batt_mc === 0)))
      ? s.batt_temp_mc : s.tz_batt_mc;
    setTxt('battTemp', fTmc(liveBattMc));
    /* battery thresholds: warn >= 40 °C, danger >= 43 °C (hard limit) */
    if (isNum(liveBattMc) && liveBattMc >= 43000) {
      setState('battTemp', 'bad');
    } else if (isNum(liveBattMc) && liveBattMc >= 40000) {
      setState('battTemp', 'warn');
    } else {
      setState('battTemp', '');
    }

    /* batt_custom 0=原厂 1=已校准 2=学习中; chem 0=LCO 1=Si-C 2=老旧 */
    setTxt('battMode',
      (['原厂', '已校准', '学习中'][isNum(s.batt_custom) ? s.batt_custom : -1] || '–') +
      ' · ' +
      (['LCO', 'Si-C', '老旧'][isNum(s.chem_profile) ? s.chem_profile : -1] || '–'));

    /* Stage C UX: battery-learning diagnostics (batt_diag, cmd 0x0C). */
    var bd = s.batt_diag;
    if (bd && isNum(bd.last_event)) {
      var ev = bd.last_event;
      var diagTxt = '未开始学习';
      if (ev === 3 || ev === 4) {
        diagTxt = '学习中 · 起点 ' +
          (isNum(bd.start_raw) ? bd.start_raw.toFixed(0) : '0') + '%' +
          ' · 已累计 ' + fComma(bd.int_mah) + ' mAh' +
          ' · 尾流 ' + (isNum(bd.cv_hold_sec) ? bd.cv_hold_sec.toFixed(0) : '0') +
          '/60s';
      } else if (ev === 1 || ev === 2) {
        diagTxt = '等待从 ≤80% 电量开始充电';
      } else if (ev === 5) {
        diagTxt = '起点高于 80% · 窗口已重置，等待重新充电';
      } else if (ev === 6) {
        diagTxt = '检测到放电 · 窗口已重置';
      } else if (ev === 7) {
        diagTxt = '休眠间隔超限 · 已重新锚定';
      } else if (ev === 8) {
        diagTxt = '电量计跳变 · 窗口已重置';
      } else if (ev === 9) {
        diagTxt = '已提交校准 · ' + fComma(bd.last_commit_mah) + ' mAh';
      } else if (ev === 10) {
        diagTxt = '累计容量超出范围 · 已丢弃';
      } else if (ev === 11) {
        diagTxt = '已从校准文件恢复';
      } else if (ev === 12) {
        diagTxt = '充电器已拔出 · 停止累计';
      }
      setTxt('battDiag', diagTxt);
    } else {
      setTxt('battDiag', '–');
    }

    /* 建议温和快充：#battWarn 在 dcir_mohm>=150 或 fcc_mah>=5200 时显示 */
    var bw = $('battWarn');
    if (bw) {
      bw.classList.toggle('off', !((isNum(s.dcir_mohm) && s.dcir_mohm >= 150) ||
                                   (isNum(s.fcc_mah) && s.fcc_mah >= 5200)));
    }

    /* system panel */
    setTxt('zram', (s.zram_algo && s.zram_algo.length) ? s.zram_algo : '–');
    setTxt('extm', isNum(s.extm) ? (s.extm ? '开启' : '关闭') : '–');
    setTxt('f2fs', isNum(s.f2fs_gc) ? String(s.f2fs_gc) : '–');
    setTxt('ufsAb', fUfs(s.ufs_life_a, s.ufs_life_b));
    setTxt('abi', isNum(s.abi) ? 'v' + s.abi : '–');

    /* #30: UFS wear hint — highlight hero #qUfs and the panel cells */
    var ufsWarn = (isNum(s.ufs_life_a) && s.ufs_life_a >= 7) ||
                  (isNum(s.ufs_life_b) && s.ufs_life_b >= 7) ||
                  (isNum(s.ufs_eol) && s.ufs_eol >= 2);
    setState('qUfs', ufsWarn ? 'warn' : '');
    setState('ufsAb', ufsWarn ? 'warn' : '');
    setState('ufsEol', ufsWarn ? 'warn' : '');
    setTxt('ufsEol', ufsWarn
      ? (isNum(s.ufs_eol) ? String(s.ufs_eol) : '–') + ' · 建议保留 10-15% 空闲空间'
      : (isNum(s.ufs_eol) ? String(s.ufs_eol) : '–'));

    if (Date.now() >= errUntil) {
      errUntil = 0;
      setTxt('msg', '');
      var t = new Date();
      setTxt('beat', ('0' + t.getHours()).slice(-2) + ':' +
                     ('0' + t.getMinutes()).slice(-2) + ':' +
                     ('0' + t.getSeconds()).slice(-2));
    }
    paintCtl();
  }

  /* ---------------- polling ---------------- */
  /* refreshSeq is independent of the mutation queue: polling and mutations
   * must not invalidate each other's bookkeeping.  Only the newest refresh is
   * allowed to touch the DOM and clear `busy`. */
  function refresh() {
    if (busy) { return; }
    busy = true;
    var myRefresh = ++refreshSeq;
    runCli('status').then(function (res) {
      if (myRefresh !== refreshSeq) { return; }
      busy = false;
      render(parse(res.out));
    }, function () {
      if (myRefresh !== refreshSeq) { return; }
      busy = false;
      render(null);
    });
  }

  /* Force a refresh even when a poll is still in flight. */
  function forceRefresh() {
    busy = false;
    refresh();
  }

  function start() {
    if (timer) { return; }
    timer = setInterval(refresh, TICK);
  }

  function stop() {
    if (timer) {
      clearInterval(timer);
      timer = null;
    }
  }

  /* ---------------- interactions ---------------- */
  function bindSeg() {
    var seg = $('seg');
    if (!seg) { return; }
    seg.addEventListener('click', function (ev) {
      /* closest() keeps the hit-test correct even when the click lands on the
       * thumb span or a text node inside the button. */
      var b = ev.target && ev.target.closest
        ? ev.target.closest('button[data-p]')
        : null;
      if (!b) { return; }
      var n = parseInt(b.getAttribute('data-p'), 10);
      if (!(n >= 0 && n <= 2)) { return; }

      errUntil = 0;
      pendingSeg++;
      paintProfile(n);                     /* optimistic */
      enqueue(function () {
        var pre = (n < 2 && curApex === 1)
          ? runCli('set-apex 0', 15000).then(function (ar) {
              var aj = parse(ar.out);
              if (ar.ok && aj && aj.ok === true) { curApex = 0; }
            })
          : Promise.resolve();
        return pre.then(function () { return runCli('set-profile ' + n); }).then(function (res) {
          var r = parse(res.out);
          if (!res.ok || !r || r.ok !== true) {
            showErr('切档失败 ' +
              (r && isNum(r.err) ? r.err : (res.ok ? '格式' : res.errno)));
            return;
          }
          errUntil = 0;
          /* Animation scales are pure framework settings; persist the
           * profile only AFTER the kernel accepted it. */
          return applyAnimScales(n).then(function () {
            return runCli('save-conf profile ' + n).then(function (res2) {
              var r2 = parse(res2.out);
              if (!res2.ok || !r2 || r2.ok !== true) { showErr('保存失败'); }
            });
          });
        });
      }).then(function () {}, function () {}).then(function () {
        pendingSeg--;
        if (pendingSeg <= 0) { pendingSeg = 0; forceRefresh(); }
      });
    });
  }

  function bindTabs() {
    var tabs = $('tabs');
    if (!tabs) { return; }
    tabs.addEventListener('click', function (ev) {
      var b = ev.target && ev.target.closest
        ? ev.target.closest('button[data-t]')
        : null;
      if (!b) { return; }
      var t = parseInt(b.getAttribute('data-t'), 10);
      if (t >= 0 && t < 4) { paintTab(t); }
    });
  }

  function bindVisibility() {
    /* `visibilitychange` is the authoritative signal for "went to background";
     * `pagehide` covers teardown.  We deliberately do NOT stop on `blur` --
     * that fires whenever the WebView loses focus (e.g. an in-page tap) and
     * would freeze polling while the page is still visible. */
    document.addEventListener('visibilitychange', function () {
      if (document.visibilityState === 'hidden') {
        stop();
      } else {
        refresh();
        start();
      }
    });
    window.addEventListener('pagehide', stop);
    window.addEventListener('pageshow', function () { refresh(); start(); });
  }

  /* ---------------- Stage 3 controls ---------------- */

  /* Kernel mutation: run cmd, verify {ok:true}, then persist via save-conf
   * (also verified).  Always called from inside enqueue(). */
  function doMutate(cmd, save, onOk) {
    return runCli(cmd).then(function (res) {
      var r = parse(res.out);
      if (!res.ok || !r || r.ok !== true) {
        var e = errNum(r, res);
        showErr((cmd.indexOf('set-charge') === 0 && e === 22)
          ? '充电参数无效或被拒 (EINVAL)；高温/无线/NTC 由内核动态钳流或停充'
          : ('失败 ' + (e || '无响应')));
        forceRefresh();
        return false;
      }
      if (onOk) { onOk(); paintCtl(); }
      if (!save) {
        errUntil = 0;
        var dot = $('dot');
        if (dot) { dot.className = 'dot ok'; }
        setTxt('msg', '');
        forceRefresh();
        return true;
      }
      return runCli('save-conf ' + save).then(function (res2) {
        var r2 = parse(res2.out);
        if (!res2.ok || !r2 || r2.ok !== true) {
          showErr('保存失败');
        } else {
          errUntil = 0;
          var dot2 = $('dot');
          if (dot2) { dot2.className = 'dot ok'; }
          setTxt('msg', '');
        }
        forceRefresh();
        return !!(r2 && r2.ok === true);
      });
    });
  }

  function clampGuard() {
    if (!clampsReady) { showErr('状态读取中，请稍候'); return false; }
    return true;
  }

  function toggleClamp() {
    return enqueue(function () {
      if (!clampGuard()) { return null; }
      var n = (curClamps ^ 1) & 0x3f;      /* bit 0 = ODIN_CLAMP_PERFD_MINFREQ */
      return doMutate('set-clamps ' + n, 'clamps ' + n,
        function () { curClamps = n; });
    });
  }


  function toggle120() {
    return enqueue(function () {
      if (!clampGuard()) { return null; }
      var n = (curClamps ^ 0x10) & 0x3f;   /* bit4 = ODIN_CLAMP_DSI_120HZ */
      return doMutate('set-clamps ' + n, 'clamps ' + n,
        function () { curClamps = n; });
    });
  }

  /* bits 1..3 complete the six-bit mask.  Toggling one bit never touches
   * another: the new mask is composed locally and written as a whole. */
  function toggleBit(mask) {
    return enqueue(function () {
      if (!clampGuard()) { return null; }
      var n = (curClamps ^ mask) & 0x3f;
      return doMutate('set-clamps ' + n, 'clamps ' + n,
        function () { curClamps = n; });
    });
  }
  function toggleZram() { return toggleBit(0x02); }
  function toggleLz4() { return toggleBit(0x04); }
  function toggleBwmon() { return toggleBit(0x08); }

  function toggleCup() {
    return enqueue(function () {
      if (!clampGuard()) { return null; }
      var n = (curClamps ^ 0x20) & 0x3f;   /* bit5 = ODIN_CLAMP_CUP_HBM_GUARD */
      return doMutate('set-clamps ' + n, 'clamps ' + n,
        function () { curClamps = n; });
    });
  }
  /* True bypass: PMIC restrict_chg stops the pack's charge current while
   * VBUS keeps feeding VSYS (zero cell throughput).  Never input_suspend. */
  function toggleBypass() {
    return enqueue(function () {
      var n = curBypass ? 0 : 1;
      /* Manual bypass is session-only: never persist bypass=1. */
      return doMutate('set-charge ' + n + ' ' + curCharge + ' ' + curWatt,
        'charge 0,' + curCharge + ',' + curWatt,
        function () { curBypass = n; });
    });
  }

  function toggleWake() {
    return enqueue(function () {
      var n = curWake ? 0 : 1;
      return doMutate('wakelock ' + n, 'wakelock ' + n,
        function () { curWake = n; });
    });
  }

  /* lim / wt may be null: the missing half is read from the shadow state at
   * execution time, so a rapid 80% + 33W pair composes to 0,80,33. */
  function applyCharge(lim, wt) {
    return enqueue(function () {
      var l = (lim === null) ? curCharge : lim;
      var w = (wt === null) ? curWatt : wt;
      return doMutate('set-charge ' + curBypass + ' ' + l + ' ' + w,
        'charge 0,' + l + ',' + w,
        function () { curCharge = l; curWatt = w; });
    });
  }

  function pickChem(n) {
    return enqueue(function () {
      if (curCustom === 1) {
        /* already calibrated: switch chemistry cleanly only on kernel ack */
        return doMutate('battery-cal 1 ' + n, 'battery_cal 1,' + n,
          function () { curChem = n; chemDirty = false; });
      }
      if (curCustom === 2) {
        /* learning in flight: sync the chemistry to the kernel now */
        return doMutate('battery-cal 2 ' + n, '',
          function () { curChem = n; chemDirty = false; });
      }
      chemDirty = true;
      curChem = n;
      paintCtl();
      return null;
    });
  }

  /* Android framework package manager compile only (non-kernel). */
  function doDex() {
    if (dexBusy) { return; }
    var el = $('dexPkg');
    var v = el ? (el.value || '').trim() : '';
    if (!/^[a-zA-Z0-9._]{3,128}$/.test(v)) { showErr('包名非法'); return; }
    dexBusy = true;
    exec('/system/bin/cmd package compile -m speed-profile -f ' + v, 30000).then(function (res) {
      dexBusy = false;
      if (res.ok) { showOk('编译完成'); }
      else { showErr('编译失败 ' + res.errno); }
      forceRefresh();
    });
  }

  /* Android framework property set via setprop (non-kernel); hwui_vk is
   * persisted through the CLI config helper. */
  function setVk(v) {
    return enqueue(function () {
      vkDirty = true;
      return exec('setprop debug.hwui.renderer ' + (v ? 'skiavk' : 'skiagl')).then(function (res) {
        if (!res.ok) {
          showErr('设置失败 ' + res.errno);
          vkDirty = false;
          return;
        }
        return runCli('save-conf hwui_vk ' + v).then(function (res2) {
          var r2 = parse(res2.out);
          if (!res2.ok || !r2 || r2.ok !== true) {
            showErr('保存失败');
            vkDirty = false;
            return;
          }
          vkSel = v;
          vkDirty = false;
          showOk(v ? '已切换 SkiaVK' : '已切换 SkiaGL');
          paintCtl();
        });
      });
    });
  }

  function loadVk() {
    /* non-kernel: read the persisted hwui_vk key through the CLI helper */
    return runCli('get-conf hwui_vk').then(function (res) {
      if (vkDirty) { return; }
      var j = parse(res.out);
      var v = (res.ok && j && j.ok === true &&
               String(j.value) === '1') ? 1 : 0;
      vkSel = v;
      paintCtl();
    });
  }

  function loadApex() {
    return runCli('status', 4000).then(function (res) {
      var j = parse(res.out);
      if (j && j.ok === true) {
        curApex = j.apex_active ? 1 : 0;
        paintCtl();
      }
    });
  }

  function toggleApex() {
    if (apexBusy) { return; }
    apexBusy = true;
    enqueue(function () {
      var target = curApex ? '0' : '1';
      setTxt('apexState', target === '1' ? '准备中…' : '复原中…');
      return runCli('set-apex ' + target, 20000).then(function (res) {
        var j = parse(res.out);
        if (res.ok && j && j.ok === true) {
          curApex = j.active ? 1 : 0;
          showOk(curApex ? 'Apex 已开启' : '已复原日常模式');
        } else {
          showErr('Apex 切换失败');
        }
        apexBusy = false;
        paintCtl();
        forceRefresh();
      }, function () {
        apexBusy = false;
        showErr('Apex 切换失败');
        paintCtl();
      });
    });
  }

  function paintCtl() {
    var i, q, on;

    q = $('pillPerfd');
    if (q) { q.classList.toggle('on', (curClamps & 1) === 1); }
    q = $('pillWake');
    if (q) { q.classList.toggle('on', curWake === 1); }
    q = $('pillWake2');
    if (q) { q.classList.toggle('on', curWake === 1); }
    q = $('pill120');
    if (q) { q.classList.toggle('on', (curClamps & 0x10) === 0x10); }
    q = $('pillCup');
    if (q) { q.classList.toggle('on', (curClamps & 0x20) === 0x20); }
    q = $('pillZram');
    if (q) { q.classList.toggle('on', (curClamps & 0x02) === 0x02); }
    q = $('pillLz4');
    if (q) { q.classList.toggle('on', (curClamps & 0x04) === 0x04); }
    q = $('pillBwmon');
    if (q) { q.classList.toggle('on', (curClamps & 0x08) === 0x08); }
    q = $('cfgBad');
    if (q) { q.classList.toggle('off', curCfgBad !== 1); }
    q = $('pillBypass');
    if (q) { q.classList.toggle('on', curBypass === 1); }

    q = document.querySelectorAll('[data-cl]');
    for (i = 0; i < q.length; i++) {
      on = parseInt(q[i].getAttribute('data-cl'), 10) === curCharge;
      q[i].classList.toggle('on', on);
    }
    q = document.querySelectorAll('[data-wt]');
    for (i = 0; i < q.length; i++) {
      on = parseInt(q[i].getAttribute('data-wt'), 10) === curWatt;
      q[i].classList.toggle('on', on);
    }
    q = document.querySelectorAll('[data-chem]');
    for (i = 0; i < q.length; i++) {
      on = parseInt(q[i].getAttribute('data-chem'), 10) === curChem;
      q[i].classList.toggle('on', on);
    }
    q = document.querySelectorAll('[data-gc]');
    for (i = 0; i < q.length; i++) {
      on = parseInt(q[i].getAttribute('data-gc'), 10) === curGc;
      q[i].classList.toggle('on', on);
    }
    q = $('vkGl');
    if (q) { q.classList.toggle('on', vkSel === 0); }
    q = $('vkVk');
    if (q) { q.classList.toggle('on', vkSel === 1); }
    q = $('apexBtn');
    if (q) {
      q.classList.toggle('on', curApex === 1);
      q.textContent = curApex === 1 ? '退出并复原' : '开启极限准备';
    }
    q = $('autoBypassBtn');
    if (q) { q.classList.toggle('on', curAutoBypass === 1); }
    if (!apexBusy) {
      setTxt('apexState', curApex === 1 ? '已就绪（纯内存）' : '待命');
    }
  }

  /* ---------------- Stage C.1: GPU status & maintenance ---------------- */
  /* Pure Android framework queries/properties below (not kernel nodes). */
  function loadGpuStatus() {
    return exec('getprop ro.gfx.driver.1; getprop ro.hardware.vulkan; getprop ro.opengles.version; ls /vendor/lib64/hw/vulkan.adreno.so /vendor/lib64/libOpenCL.so', 4000).then(function (res) {
      var L = (res.out || '').split(/\r?\n/);
      setTxt('gpuVer', (L[0] || '–').trim() || '–');
      var okv = false, oko = false;
      for (var i = 0; i < L.length; i++) {
        if (L[i].indexOf('vulkan.adreno.so') >= 0) { okv = true; }
        if (L[i].indexOf('libOpenCL.so') >= 0) { oko = true; }
      }
      setTxt('vkStat', (L[1] || '').trim() + ' ' + (okv ? '✓ 已加载' : '✗ 缺失'));
      setTxt('oclStat', oko ? '✓ libOpenCL 就绪' : '✗ 缺失');
    });
  }

  /* Android GPU shader cache directories and framework package manager;
   * these are Android user-space paths/services, not kernel nodes. */
  function rebuildShader() {
    if (maintBusy) { return; }
    maintBusy = true;
    exec('rm -rf /data/vendor/gpu/* /data/misc/gpu/* /data/user/*/*/code_cache/com.android.opengl.shaders_cache* /data/user/*/*/code_cache/com.android.skia.shaders_cache* ; echo ok', 15000).then(function (res) {
      maintBusy = false;
      if (res.ok) { showOk('着色器缓存已重建（下次启动生效）'); } else { showErr('重建失败'); }
    });
  }

  /* Android framework package compilation only (non-kernel). */
  function compileCoreUi() {
    if (maintBusy) { return; }
    maintBusy = true;
    setTxt('msg', '核心 UI speed 编译中…');
    exec('for p in com.android.systemui com.miui.home com.android.settings; do cmd package compile -m speed -f $p 2>&1; done; echo done', 60000).then(function (res) {
      maintBusy = false;
      if (res.ok) { showOk('核心 UI speed 编译完成'); } else { showErr('编译失败'); }
    });
  }

  function calExport() {
    return runCli('cal-export', 4000).then(function (res) {
      var j = parse(res.out);
      if (!res.ok || !j || j.ok !== true) { showErr('导出失败'); return; }
      var obj = { batt_cal: j.batt_cal || '', awb_cal: j.awb_cal || '' };
      var box = $('calBox');
      if (box) { box.value = JSON.stringify(obj); }
      showOk('已导出到文本框');
    });
  }

  function calImport() {
    var box = $('calBox');
    if (!box) { return; }
    var obj;
    try { obj = JSON.parse(box.value); } catch (e) { showErr('JSON 格式错误'); return; }
    if (!obj || typeof obj !== 'object') { showErr('JSON 格式错误'); return; }
    var items = [];
    if (typeof obj.batt_cal === 'string' && obj.batt_cal.length) {
      if (!/^[A-Za-z0-9+/=]+$/.test(obj.batt_cal)) { showErr('batt_cal 格式非法'); return; }
      items.push(obj.batt_cal);
    }
    if (typeof obj.awb_cal === 'string' && obj.awb_cal.length) {
      if (!/^[A-Za-z0-9+/=]+$/.test(obj.awb_cal)) { showErr('awb_cal 格式非法'); return; }
      items.push(obj.awb_cal);
    }
    if (!items.length) { showErr('没有可导入的内容'); return; }
    enqueue(function () {
      var i = 0;
      function next() {
        if (i >= items.length) { showOk('校准已导入（重启后生效）'); return; }
        var b64 = items[i++];
        return runCli('cal-import ' + b64, 6000).then(function (res) {
          var j = parse(res.out);
          if (!res.ok || !j || j.ok !== true) { showErr('导入失败'); return; }
          return next();
        });
      }
      return next();
    });
  }

  function bindCtl() {
    var i, q;

    q = $('pillPerfd');
    if (q) { q.addEventListener('click', toggleClamp); }
    q = $('pillWake');
    if (q) { q.addEventListener('click', toggleWake); }
    q = $('pillWake2');
    if (q) { q.addEventListener('click', toggleWake); }
    q = $('pill120');
    if (q) { q.addEventListener('click', toggle120); }
    q = $('pillCup');
    if (q) { q.addEventListener('click', toggleCup); }
    q = $('pillBypass');
    if (q) { q.addEventListener('click', toggleBypass); }
    q = $('pillZram');
    if (q) { q.addEventListener('click', toggleZram); }
    q = $('pillLz4');
    if (q) { q.addEventListener('click', toggleLz4); }
    q = $('pillBwmon');
    if (q) { q.addEventListener('click', toggleBwmon); }

    q = document.querySelectorAll('[data-cl]');
    for (i = 0; i < q.length; i++) {
      q[i].addEventListener('click', function () {
        applyCharge(parseInt(this.getAttribute('data-cl'), 10), null);
      });
    }
    q = document.querySelectorAll('[data-wt]');
    for (i = 0; i < q.length; i++) {
      q[i].addEventListener('click', function () {
        applyCharge(null, parseInt(this.getAttribute('data-wt'), 10));
      });
    }
    q = document.querySelectorAll('[data-chem]');
    for (i = 0; i < q.length; i++) {
      q[i].addEventListener('click', function () {
        pickChem(parseInt(this.getAttribute('data-chem'), 10));
      });
    }
    q = $('btLearn');
    if (q) {
      q.addEventListener('click', function () {
        enqueue(function () {
          /* Start a learning cycle and overwrite any stale battery_cal
           * line in config.conf so a reboot cannot resurrect old FCC. */
          return doMutate('battery-cal 2 ' + curChem,
            'battery_cal 2,' + curChem,
            function () { curCustom = 2; chemDirty = false; });
        });
      });
    }
    q = $('btReset');
    if (q) {
      q.addEventListener('click', function () {
        enqueue(function () {
          return runCli('battery-cal 0 0').then(function (res) {
            var r = parse(res.out);
            if (!res.ok || !r || r.ok !== true) {
              showErr('失败 ' + (errNum(r, res) || '无响应'));
              forceRefresh();
              return false;
            }
            return runCli('cal-clear').then(function (res2) {
              var r2 = parse(res2.out);
              if (!res2.ok || !r2 || r2.ok !== true) {
                showErr('清除校准失败');
                forceRefresh();
                return false;
              }
              return runCli('save-conf battery_cal 0,0').then(function (res3) {
                var r3 = parse(res3.out);
                if (!res3.ok || !r3 || r3.ok !== true) {
                  showErr('保存失败');
                } else {
                  errUntil = 0;
                  setTxt('msg', '');
                }
                curChem = 0; curCustom = 0; chemDirty = false;
                paintCtl();
                forceRefresh();
                return true;
              });
            });
          });
        });
      });
    }

    q = document.querySelectorAll('[data-gc]');
    for (i = 0; i < q.length; i++) {
      q[i].addEventListener('click', function () {
        var v = parseInt(this.getAttribute('data-gc'), 10);
        enqueue(function () {
          return doMutate('storage-gc ' + v, 'storage_gc ' + v,
            function () { curGc = v; });
        });
      });
    }

    q = $('ttlSave');
    if (q) {
      q.addEventListener('click', function () {
        var el = $('ttlIn');
        var v = el ? parseInt(el.value, 10) : NaN;
        if (!(v >= 200 && v <= 3000)) { showErr('TTL 200–3000 ms'); return; }
        enqueue(function () {
          return doMutate('set-ttl ' + v, 'ttl_ms ' + v, null);
        });
      });
    }
    q = $('designSave');
    if (q) {
      q.addEventListener('click', function () {
        var el = $('designIn');
        var v = el ? parseInt(el.value, 10) : NaN;
        if (!(v >= 0 && v <= 100000)) { showErr('design 0–100000 mAh'); return; }
        enqueue(function () {
          return doMutate('set-design ' + v, 'design_mah ' + v, null);
        });
      });
    }
    q = $('autoBypassBtn');
    if (q) {
      (function (btn) {
        btn.addEventListener('click', function () {
          var n = curAutoBypass ? 0 : 1;
          enqueue(function () {
            return doMutate('set-auto-bypass ' + n, 'auto_bypass ' + n,
              function () { curAutoBypass = n; });
          });
        });
      }($('autoBypassBtn')));
    }
    q = $('cfgBadClear');
    if (q) {
      q.addEventListener('click', function () {
        enqueue(function () {
          return runCli('clear-bad').then(function (r) {
            var j = parse(r.out);
            if (r.ok && j && j.ok === true) {
              curCfgBad = 0;
              forceRefresh();
              return true;
            }
            showErr('清除失败');
            return false;
          });
        });
      });
    }
    q = $('dexBtn');
    if (q) { q.addEventListener('click', doDex); }
    q = $('vkGl');
    if (q) { q.addEventListener('click', function () { setVk(0); }); }
    q = $('vkVk');
    if (q) { q.addEventListener('click', function () { setVk(1); }); }
    q = $('apexBtn');
    if (q) { q.addEventListener('click', toggleApex); }
    q = $('shaderBtn');
    if (q) { q.addEventListener('click', rebuildShader); }
    q = $('coreUiBtn');
    if (q) { q.addEventListener('click', compileCoreUi); }
    q = $('calExport');
    if (q) { q.addEventListener('click', calExport); }
    q = $('calImport');
    if (q) { q.addEventListener('click', calImport); }
  }

  /* ---------------- boot ---------------- */
  function init() {
    bindSeg();
    bindTabs();
    bindVisibility();
    bindCtl();
    loadVk();
    loadGpuStatus();
    paintTab(0);
    paintProfile(1);
    paintCtl();
    refresh();
    start();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    init();
  }
}());
