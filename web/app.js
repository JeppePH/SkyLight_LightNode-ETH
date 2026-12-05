(() => {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const MODES = ['Art-Net (timed)', 'Art-Net (sync)', 'Test pattern: white', 'Test pattern: rainbow'];

  const S = {
    st: null,          // last /api/status
    prev: null,        // previous /api/status (for rates)
    prevAt: 0,
    rate: { dmx: 0, shown: 0 },
    offline: false,
    cfg: null,         // last /api/config
    busy: false,       // a save / restart / confirm is in flight
    autoConfirm: location.hash === '#confirm',
  };

  // ---------------------------------------------------------------- helpers
  async function api(path, body, timeoutMs) {
    const ctl = new AbortController();
    const timer = setTimeout(() => ctl.abort(), timeoutMs || 4000);
    try {
      const opt = { cache: 'no-store', signal: ctl.signal };
      if (body !== undefined) {
        opt.method = 'POST';
        opt.headers = { 'Content-Type': 'application/json' };
        opt.body = JSON.stringify(body);
      }
      const r = await fetch(path, opt);
      let data = null;
      try { data = await r.json(); } catch (e) { /* not JSON */ }
      return { ok: r.ok, status: r.status, data };
    } finally {
      clearTimeout(timer);
    }
  }

  function fmtUptime(sec) {
    const d = Math.floor(sec / 86400);
    const h = Math.floor((sec % 86400) / 3600);
    const m = Math.floor((sec % 3600) / 60);
    const s = sec % 60;
    const p = (n) => String(n).padStart(2, '0');
    return (d ? d + 'd ' : '') + p(h) + ':' + p(m) + ':' + p(s);
  }

  function fmtAge(ms) {
    if (ms < 0) return 'no data yet';
    if (ms < 1500) return 'now';
    if (ms < 60000) return (ms / 1000).toFixed(0) + ' s ago';
    return Math.floor(ms / 60000) + ' min ago';
  }

  function setText(id, text) {
    const e = $(id);
    if (e.textContent !== text) e.textContent = text;
  }

  function show(id, on) { $(id).hidden = !on; }

  // ---------------------------------------------------------------- outputs table (built once)
  function buildOutputs() {
    const body = $('outs');
    for (let i = 0; i < 8; i++) {
      const tr = document.createElement('tr');
      for (let c = 0; c < 4; c++) {
        const td = document.createElement('td');
        if (c === 3) {
          const dot = document.createElement('span');
          dot.className = 'dot';
          td.appendChild(dot);
        }
        tr.appendChild(td);
      }
      tr.cells[0].textContent = 'OUT ' + (i + 1);
      body.appendChild(tr);
    }
  }

  // ---------------------------------------------------------------- live status
  function renderStatus(s) {
    const n = s.node, nt = s.net, o = s.out;

    document.title = n.name;
    setText('name', n.name);
    setText('hostline', n.hostname + '.local  \u00b7  ' + nt.ip + '  \u00b7  MAC ' + n.mac);

    const lb = $('linkbadge');
    lb.textContent = nt.link ? 'Link ' + nt.mbps + ' Mbps' : 'No link';
    lb.className = 'badge ' + (nt.link ? 'ok' : 'bad');

    // banners
    show('b-safe', n.safe);
    show('b-defaults', !n.safe && n.defaults);
    show('b-locate', o.locate);
    const idBtn = $('identify');
    idBtn.classList.toggle('on', o.locate);
    setText('identify', o.locate ? 'Stop identify' : 'Identify');

    show('b-pending', nt.pending);
    if (nt.pending) {
      setText('pendingText', 'Network change pending (' + nt.ip + '). ' +
        (nt.byArtnet ? 'It came from an Art-Net controller; ' : 'You reached the node on its new address; ') +
        'confirm it, or it reverts to the previous settings in ' + nt.secs + ' s.');
    }

    // live
    setText('liveMode', MODES[o.mode] || ('mode ' + o.mode));
    const last = o.first + o.ports * o.upo - 1;
    setText('liveOut', o.ports + ' outputs \u00d7 ' + o.leds + ' LEDs  \u00b7  ' + o.upo + ' universe' + (o.upo > 1 ? 's' : '') +
      ' each  \u00b7  universes ' + o.first + '\u2013' + last);
    setText('liveDmx', (S.rate.dmx).toFixed(0) + ' packets/s  \u00b7  last ' + fmtAge(o.lastDmx) + '  \u00b7  ' + o.polls + ' polls');
    setText('liveShown', S.rate.shown.toFixed(1) + ' fps  (update speed ' + o.hz + ' Hz, this setup can do ' + o.maxHz + ' Hz)');
    setText('liveCtl', o.controller || 'none yet');

    const warn = $('rateWarn');
    if (o.hz > o.maxHz) {
      warn.hidden = false;
      warn.textContent = 'The update speed (' + o.hz + ' Hz) is higher than ' + o.leds + ' LEDs per output can be refreshed (' +
        o.maxHz + ' Hz). The node runs at ' + o.maxHz + ' Hz at most; lower the update speed or the universes-per-output DIP switches.';
    } else {
      warn.hidden = true;
    }

    const rows = $('outs').rows;
    for (let i = 0; i < 8 && i < rows.length; i++) {
      const u0 = o.first + i * o.upo;
      rows[i].cells[1].textContent = o.upo > 1 ? u0 + '\u2013' + (u0 + o.upo - 1) : String(u0);
      rows[i].cells[2].textContent = String(o.leds);
      rows[i].cells[3].firstChild.className = 'dot' + (((o.active >> i) & 1) ? ' on' : '');
    }

    // node
    setText('nodeAddr', nt.ip + ' / ' + nt.mask + '  (base ' + nt.base + ' + DIP ' + nt.offset + ')');
    setText('nodeGw', nt.gw === '0.0.0.0' ? 'none' : nt.gw);
    setText('nodeMac', n.mac);
    setText('nodeDip', '0x' + n.dip.toString(16).toUpperCase().padStart(2, '0') + '  (address +' + nt.offset + ', ' + (MODES[o.mode] || '?') + ', ' + o.upo + ' universe' + (o.upo > 1 ? 's' : '') + ' per output)');
    setText('nodeCfg', n.config + (n.recovery !== 'none' ? '  \u00b7  started in ' + n.recovery.toUpperCase() + ' mode' : ''));
    setText('nodeUp', fmtUptime(n.uptime));
    setText('nodeFw', n.fw);
    setText('assigned', assignedIp(form.ipbase.value || nt.base, nt.offset)); // follows what is typed in the form
  }

  function assignedIp(base, offset) {
    const p = String(base).trim().split('.');
    if (p.length !== 4 || p.some((x) => !/^\d{1,3}$/.test(x))) return '?';
    const last = Math.min(254, parseInt(p[3], 10) + offset);
    return p[0] + '.' + p[1] + '.' + p[2] + '.' + last;
  }

  function updateRates(s) {
    const now = performance.now();
    if (S.prev && now > S.prevAt) {
      const dt = (now - S.prevAt) / 1000;
      const dDmx = s.out.dmx - S.prev.out.dmx;
      const dShown = s.out.shown - S.prev.out.shown;
      if (dDmx >= 0 && dShown >= 0) { // a counter that went backwards means the node restarted
        S.rate.dmx = dDmx / dt;
        S.rate.shown = dShown / dt;
      } else {
        S.rate.dmx = 0;
        S.rate.shown = 0;
      }
    }
    S.prev = s;
    S.prevAt = now;
  }

  async function tick() {
    let delay = 1000;
    if (document.hidden || S.busy) {
      delay = 1000;
    } else {
      try {
        const r = await api('/api/status', undefined, 3000);
        if (r.ok && r.data) {
          S.offline = false;
          show('b-offline', false);
          updateRates(r.data);
          S.st = r.data;
          renderStatus(r.data);
          if (!S.cfg) await loadConfig();
          if (S.autoConfirm && r.data.net.pending) {
            S.autoConfirm = false;
            history.replaceState(null, '', location.pathname);
            await confirmNow();
          } else if (S.autoConfirm && !r.data.net.pending && S.st) {
            S.autoConfirm = false; // nothing (left) to confirm
            history.replaceState(null, '', location.pathname);
          }
        } else {
          throw new Error('bad status');
        }
      } catch (e) {
        S.offline = true;
        show('b-offline', true);
        S.prev = null;
      }
    }
    setTimeout(tick, delay);
  }

  // ---------------------------------------------------------------- settings form
  const form = $('cfg');

  function fillForm(c) {
    form.ipbase.value = c.ipbase;
    form.subnet.value = c.subnet;
    form.gateway.value = c.gateway;
    form.colororder.value = c.colororder;
    form.updateSpeed.value = c.updateSpeed;
    form.startuni.value = c.startuni;
    form.shortname.value = c.shortname;
    form.longname.value = c.longname;
    form.shortname.placeholder = c.defaultShort;
    form.longname.placeholder = c.defaultLong;
    form.remoteprog.checked = c.remoteprog;
    form.keep.checked = false; // never carried over from a previous edit
    countChars();
    if (S.st) setText('assigned', assignedIp(c.ipbase, S.st.net.offset));
    formMsg();
  }

  async function loadConfig() {
    const r = await api('/api/config');
    if (r.ok && r.data) {
      S.cfg = r.data;
      fillForm(r.data);
    }
  }

  function countChars() {
    setText('shortCount', '(' + form.shortname.value.length + '/17)');
    setText('longCount', '(' + form.longname.value.length + '/63)');
  }

  function formMsg(text, kind) {
    const m = $('formMsg');
    if (!text) { m.hidden = true; return; }
    m.hidden = false;
    m.textContent = text;
    m.className = 'formMsg ' + (kind === 'ok' ? 'okmsg' : 'err');
  }

  function overlay(text) {
    if (!text) { show('overlay', false); return; }
    setText('overlayText', text);
    show('overlay', true);
  }

  // Waits until the node answers again (after a restart), then reloads the page.
  async function waitForNode(text, newUrl) {
    overlay(text);
    S.busy = true;
    const t0 = Date.now();
    let seenDown = false;
    for (;;) {
      await new Promise((r) => setTimeout(r, 1000));
      let up = false;
      try { up = (await api('/api/status', undefined, 1500)).ok; } catch (e) { up = false; }
      if (!up) seenDown = true;
      if (up && (seenDown || Date.now() - t0 > 6000)) break;
      if (Date.now() - t0 > 45000) break;
    }
    if (newUrl) location.href = newUrl; else location.reload();
  }

  async function save(ev) {
    ev.preventDefault();
    if (S.busy) return;
    const body = {
      ipbase: form.ipbase.value.trim(),
      subnet: form.subnet.value.trim(),
      gateway: form.gateway.value.trim(),
      colororder: form.colororder.value,
      updateSpeed: parseInt(form.updateSpeed.value, 10),
      startuni: parseInt(form.startuni.value, 10),
      shortname: form.shortname.value.trim(),
      longname: form.longname.value.trim(),
      remoteprog: form.remoteprog.checked,
    };
    if (form.keep.checked) body.keep = true;
    if (!Number.isInteger(body.updateSpeed) || !Number.isInteger(body.startuni)) {
      formMsg('Update speed and first universe must be whole numbers.');
      return;
    }
    $('saveBtn').disabled = true;
    formMsg();
    let r;
    try {
      r = await api('/api/config', body, 8000);
    } catch (e) {
      $('saveBtn').disabled = false;
      formMsg('The node did not answer. Nothing is known to be saved; check the connection and try again.');
      return;
    }
    $('saveBtn').disabled = false;
    if (!r.ok || !r.data || !r.data.ok) {
      formMsg((r.data && r.data.error) || ('The node refused the change (HTTP ' + r.status + ').'));
      return;
    }
    const d = r.data;
    if (d.kept) {
      // Saved for good: this computer is not expected to reach the new address, so do not follow it.
      form.keep.checked = false;
      formMsg('Saved. The node now uses ' + d.newIp + ' and keeps it. It will stop answering here; ' +
        'connect it to the network that address belongs to.', 'ok');
      return;
    }
    if (d.net) {
      S.busy = true;
      overlay('Moving to ' + d.newIp + ' \u2026 opening it in a few seconds. The node reverts to its old address by itself ' +
        'if it is not confirmed within 60 s, so make sure this computer can reach the new subnet.');
      setTimeout(() => { location.href = d.newUrl; }, 4500);
      return;
    }
    if (d.restart) {
      waitForNode('Restarting the node to apply the colour order \u2026');
      return;
    }
    S.cfg = null; // reload what the node really stored
    await loadConfig();
    formMsg('Saved.', 'ok');
  }

  // ---------------------------------------------------------------- buttons
  async function confirmNow() {
    S.busy = true;
    try {
      const r = await api('/api/confirm', {});
      if (!r.ok) formMsg((r.data && r.data.error) || 'Could not confirm.');
    } catch (e) {
      formMsg('The node did not answer the confirmation.');
    }
    S.busy = false;
    S.cfg = null;
  }

  async function toggleIdentify() {
    if (!S.st) return;
    const on = !S.st.out.locate;
    try {
      await api('/api/identify', { on: on, seconds: 120 });
    } catch (e) { /* the next status poll shows the truth */ }
  }

  async function restartNode() {
    if (!confirm('Restart this node? The LEDs go dark for about ten seconds.')) return;
    let r;
    try { r = await api('/api/restart', {}); } catch (e) { return; }
    if (!r.ok) {
      formMsg((r.data && r.data.error) || 'The node refused to restart.');
      return;
    }
    waitForNode('Restarting the node \u2026');
  }

  // ---------------------------------------------------------------- init
  buildOutputs();
  form.addEventListener('submit', save);
  form.addEventListener('input', () => {
    countChars();
    if (S.st) setText('assigned', assignedIp(form.ipbase.value, S.st.net.offset));
  });
  $('revertBtn').addEventListener('click', () => { if (S.cfg) fillForm(S.cfg); else loadConfig(); });
  $('identify').addEventListener('click', toggleIdentify);
  $('confirmBtn').addEventListener('click', confirmNow);
  $('restartBtn').addEventListener('click', restartNode);
  document.addEventListener('visibilitychange', () => { if (!document.hidden) S.prev = null; });
  tick();
})();
