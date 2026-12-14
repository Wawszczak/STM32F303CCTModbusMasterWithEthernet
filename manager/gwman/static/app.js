// Small helpers for the server-rendered pages: live log, register reads, log filter.
(function () {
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
    const es = new EventSource('/api/logs/stream?host=' + encodeURIComponent(live.dataset.host));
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

  const rf = document.getElementById('readform');
  if (rf) {
    rf.addEventListener('submit', async ev => {
      ev.preventDefault();
      const out = document.getElementById('readout');
      out.textContent = '…';
      const body = new URLSearchParams(new FormData(rf));
      body.set('csrf', window.CSRF);
      const r = await fetch('/api/gw/' + rf.dataset.mac + '/read', {method: 'POST', body});
      out.textContent = JSON.stringify(await r.json());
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
        d.hidden = (q && !t.includes(q)) || (w.checked && !/ (warning|err|crit|alert|emerg) /.test(t));
      }
    };
    f.addEventListener('input', apply); w.addEventListener('change', apply);
  }
})();
