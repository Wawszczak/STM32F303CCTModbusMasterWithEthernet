// Small helpers for the server-rendered pages: live log, register reads, log filter.
(function () {
  const BASE = window.BASE || '';
  const esc = s => String(s).replace(/[&<>]/g, c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;'}[c]));

  // ISO times -> local "12 Dec 19:53" with "3 min ago" as a tooltip
  for (const el of document.querySelectorAll('[data-time]')) {
    const t = Date.parse(el.dataset.time);
    if (!t) continue;
    const d = new Date(t), mins = Math.round((Date.now() - t) / 60000);
    el.textContent = d.toLocaleString(undefined, {day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit'});
    el.title = mins < 1 ? 'just now' : mins < 120 ? mins + ' min ago' : Math.round(mins / 60) + ' h ago';
  }

  const live = document.getElementById('live');
  if (live) {
    live.scrollTop = live.scrollHeight;
    const es = new EventSource(BASE + '/api/logs/stream?host=' + encodeURIComponent(live.dataset.host));
    es.onmessage = ev => {
      const e = JSON.parse(ev.data);
      const stick = live.scrollTop + live.clientHeight >= live.scrollHeight - 20;
      const d = document.createElement('div');
      d.className = 'lv-' + e.level;
      d.innerHTML = '<span class="t">' + esc(e.t.slice(11, 19)) + '</span> ' + esc(e.msg);
      live.appendChild(d);
      while (live.children.length > 1000) live.firstChild.remove();
      if (stick) live.scrollTop = live.scrollHeight;
    };
  }

  // Register tools on the gateway page: slave picker, device type presets, read and write
  const profEl = document.getElementById('profiles');
  const PROFILES = profEl ? JSON.parse(profEl.textContent) : {};
  const READ_MAX = {1: 64, 2: 64, 3: 16, 4: 16};
  const FC_NAME = {1: 'coil', 2: 'discrete input', 3: 'holding register', 4: 'input register',
                   5: 'coil', 6: 'holding register'};

  const slaveOf = f => {
    const pick = f.querySelector('.slavepick'), other = f.querySelector('.slaveother');
    return pick.value || other.value;
  };
  const typeOf = f => {
    const t = f.querySelector('.typepick');
    return t ? t.value : '';
  };

  function setupSlave(f, onChange) {
    const pick = f.querySelector('.slavepick'), other = f.querySelector('.slaveother');
    const sync = () => {
      other.hidden = !!pick.value;
      other.required = !pick.value;
      const opt = pick.selectedOptions[0];
      const t = f.querySelector('.typepick');
      if (t) t.value = (opt && opt.dataset.type) || '';
      onChange();
    };
    pick.addEventListener('change', sync);
    sync();
  }

  async function post(url, form, extra) {
    const body = new URLSearchParams(new FormData(form));
    body.set('csrf', window.CSRF);
    body.set('slave', slaveOf(form));
    for (const [k, v] of Object.entries(extra || {})) body.set(k, v);
    const r = await fetch(url, {method: 'POST', body});
    return r.json();
  }

  function showReply(out, d, fc, addr) {
    if (d.result !== 'ok') {
      out.innerHTML = '<p class="lvl error">' + esc(d.result || 'error') + (d.error ? ': ' + esc(d.error) : '') +
        (d.detail !== undefined ? ' (' + esc(d.detail) + ')' : '') + '</p>' +
        (d.req ? '<p class="muted small mono">' + esc(d.req) + '</p>' : '');
      return;
    }
    let h = '<p class="lvl ok">ok' + (d.ms !== undefined ? ' · ' + esc(d.ms) + ' ms' : '') +
            ' <span class="muted small mono">' + esc(d.req || '') + '</span></p>';
    if (d.values && d.values.length) {
      const bits = fc <= 2;
      h += '<table class="list compact"><thead><tr><th>Address</th><th>Value</th>' + (bits ? '' : '<th>Hex</th><th>Signed</th>') + '</tr></thead><tbody>';
      d.values.forEach((v, i) => {
        const s = v > 32767 ? v - 65536 : v;
        h += '<tr><td class="mono">' + (addr + i) + '</td><td class="mono">' + (bits ? (v ? '1 · ON' : '0 · OFF') : v) + '</td>' +
             (bits ? '' : '<td class="mono">0x' + Number(v).toString(16).toUpperCase().padStart(4, '0') + '</td><td class="mono">' + s + '</td>') + '</tr>';
      });
      h += '</tbody></table>';
    }
    out.innerHTML = h;
  }

  const rf = document.getElementById('readform');
  if (rf) {
    const fc = rf.elements.fc, addr = rf.elements.addr, count = rf.elements.count;
    const presetRow = rf.querySelector('.presetrow'), preset = rf.querySelector('.preset');
    const note = rf.querySelector('.typenote'), cmax = rf.querySelector('.cmax');
    const limit = () => { count.max = READ_MAX[fc.value]; cmax.textContent = 'max ' + count.max; };
    const applyType = () => {
      const p = PROFILES[rf.elements.type.value];
      note.textContent = p ? p.note : '';
      const reads = p ? p.reads : [];
      presetRow.hidden = !reads.length;
      preset.innerHTML = '<option value="">custom: fields below</option>' +
        reads.map((r, i) => '<option value="' + i + '">' + esc(r.label) + ' (FC' + r.fc + ', ' + r.addr + (r.count > 1 ? '+' + r.count : '') + ')</option>').join('');
      if (reads.length) { preset.value = '0'; applyPreset(); }
    };
    const applyPreset = () => {
      const p = PROFILES[rf.elements.type.value];
      const r = p && p.reads[preset.value];
      if (!r) return;
      fc.value = r.fc; addr.value = r.addr; count.value = r.count; limit();
    };
    preset.addEventListener('change', applyPreset);
    rf.elements.type.addEventListener('change', applyType);
    fc.addEventListener('change', () => { preset.value = ''; limit(); });
    for (const el of [addr, count]) el.addEventListener('input', () => { preset.value = ''; });
    setupSlave(rf, applyType);
    limit();
    rf.addEventListener('submit', async ev => {
      ev.preventDefault();
      const out = document.getElementById('readout');
      out.textContent = '…';
      const f = +fc.value, a = +addr.value;
      try { showReply(out, await post(BASE + '/api/gw/' + rf.dataset.mac + '/read', rf), f, a); }
      catch (e) { out.textContent = String(e); }
    });
  }

  const wf = document.getElementById('writeform');
  if (wf) {
    const fc = wf.elements.fc, addr = wf.elements.addr, regval = wf.querySelector('.regval'),
          coil = wf.querySelector('.coilval'), warn = wf.querySelector('.outwarn');
    const outputLabel = () => {
      const p = PROFILES[typeOf(wf)];
      if (!p || addr.value === '') return '';
      const a = +addr.value, f = +fc.value;
      const o = p.outputs.find(o => o.fc === f && o.addr <= a && a < o.addr + (o.count || 1));
      return o ? p.name + ': ' + o.label : '';
    };
    const sync = () => {
      const isCoil = fc.value === '5';
      coil.hidden = !isCoil; regval.hidden = isCoil; regval.required = !isCoil;
      const o = outputLabel();
      warn.hidden = !o;
      warn.textContent = o ? '▲ This drives an output (' + o + '): a device connected to it switches.' : '';
    };
    fc.addEventListener('change', sync);
    addr.addEventListener('input', sync);
    setupSlave(wf, sync);
    wf.addEventListener('submit', async ev => {
      ev.preventDefault();
      const out = document.getElementById('writeout');
      const f = fc.value, value = f === '5' ? coil.value : regval.value;
      const req = [slaveOf(wf), f, addr.value, value].map(Number).join(',');
      const o = outputLabel();
      const text = 'Write to the device?\n\n' +
        'Slave: ' + slaveOf(wf) + '\nFunction: ' + f + ' (' + FC_NAME[f] + ')\nAddress: ' + addr.value +
        '\nValue: ' + value + (f === '5' ? (value === '1' ? ' (ON)' : ' (OFF)') : '') +
        (o ? '\n\nWARNING: this drives an output (' + o + ').' : '') +
        '\n\nOne attempt, sent now through ' + (document.title.split(' · ')[0]) + '.';
      if (!confirm(text)) { out.textContent = 'Not sent.'; return; }
      out.textContent = '…';
      try { showReply(out, await post(BASE + '/api/gw/' + wf.dataset.mac + '/write', wf, {value, confirm: req}), +f, +addr.value); }
      catch (e) { out.textContent = String(e); }
    });
  }

  const hist = document.getElementById('history');
  if (hist) {
    hist.scrollTop = hist.scrollHeight;
    const f = document.getElementById('filter'), w = document.getElementById('onlywarn');
    const apply = () => {
      const q = f.value.toLowerCase();
      for (const d of hist.children) {
        const t = d.textContent.toLowerCase();
        const level = t.split(' ', 2)[1] || '';      // "<ISODATE> <LEVEL> <MSG>" (syslog-ng t_file)
        d.hidden = (q && !t.includes(q)) || (w.checked && !/^(warning|warn|err|error|crit|alert|emerg)$/.test(level));
      }
    };
    f.addEventListener('input', apply); w.addEventListener('change', apply);
  }
  // Firmware page: while an update runs, reload the run block every 2 s
  const fwrun = document.getElementById('fwrun');
  if (fwrun && fwrun.dataset.running === '1') {
    const tick = async () => {
      try {
        const r = await fetch(fwrun.dataset.api);
        const run = await r.json();
        if (!run.running) { location.reload(); return; }
        const rows = fwrun.querySelectorAll('tbody tr');
        run.targets.forEach((t, i) => {
          const tr = rows[i];
          if (!tr) return;
          const st = tr.querySelector('.fwstate');
          st.textContent = t.state; st.className = 'fwstate ' + t.state.replace(' ', '-');
          tr.lastElementChild.textContent = t.detail;
        });
      } catch (e) { /* try again */ }
      setTimeout(tick, 2000);
    };
    setTimeout(tick, 2000);
  }
})();

// Plan page: a device type with its own lines hides the custom line fields
for (const f of document.querySelectorAll('form.adddev')) {
  const t = f.querySelector('.addtype'), c = f.querySelector('.custom');
  const sync = () => { c.hidden = !!t.value; };
  t.addEventListener('change', sync);
  sync();
}

// Bus settings: the value of a row is greyed out unless "set" is chosen;
// the topic prefix follows the name until it is edited by hand.
for (const sform of document.querySelectorAll('form.settings')) {
  for (const row of sform.querySelectorAll('.setrow[data-key]')) {
    const val = row.querySelector('.val'), modes = row.querySelectorAll('.mode');
    if (!val || !modes.length) continue;
    const sync = () => {
      const m = [...modes].find(x => x.checked);
      val.disabled = modes[0].type === 'checkbox' ? modes[0].checked : !(m && m.value === 'set');
    };
    modes.forEach(x => x.addEventListener('change', sync));
    sync();
  }
  const name = sform.querySelector('.busname'), prefix = sform.querySelector('.prefix[data-auto]');
  if (name && prefix) {
    prefix.addEventListener('input', () => { delete prefix.dataset.auto; });
    name.addEventListener('input', () => {
      if (prefix.dataset.auto === undefined) return;
      const n = name.value.trim().replace(/[^A-Za-z0-9_-]+/g, '-');
      prefix.value = n ? ((sform.dataset.root || 'modbus') + '/' + n).slice(0, 63) : '';
    });
  }
}
