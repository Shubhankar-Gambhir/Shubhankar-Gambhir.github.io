// Offset slider for the Alignment Cliff post (_includes/alignment-cliff-slider.html).
// Builds the widget inside .cliff-widget and hides the static figure it replaces.
// Fast/slow colouring comes from the measured ns, not from any model of the hardware.
(function () {
  'use strict';
  var root = document.querySelector('.cliff-widget');
  if (!root) return;
  var d;
  try { d = JSON.parse(root.dataset.cliff); } catch (e) { return; }

  var NS = 'http://www.w3.org/2000/svg';
  var sweep = d.sweep;                       // [[offset, ns], ...] at 4-byte steps
  var nsMin = Math.min.apply(null, sweep.map(function (s) { return s[1]; }));
  var nsMax = Math.max.apply(null, sweep.map(function (s) { return s[1]; }));
  var split = (nsMin + nsMax) / 2;

  function windows(n) { return Math.floor((n + d.func_bytes - 1) / d.window) - Math.floor(n / d.window) + 1; }
  function lines(n) { return Math.floor((n + d.func_bytes - 1) / d.line) - Math.floor(n / d.line) + 1; }
  function el(tag, attrs, parent, ns) {
    var e = ns ? document.createElementNS(NS, tag) : document.createElement(tag);
    for (var k in attrs) e.setAttribute(k, attrs[k]);
    if (parent) parent.appendChild(e);
    return e;
  }
  function svg(tag, attrs, parent) { return el(tag, attrs, parent, true); }
  function text(tag, attrs, parent, s) { var e = svg(tag, attrs, parent); e.textContent = s; return e; }

  // --- controls -----------------------------------------------------------
  var ctl = el('div', { class: 'cliff-controls' }, root);
  var label = el('label', { for: 'cliff-offset' }, ctl);
  label.textContent = 'Entry offset of work()';
  var input = el('input', { id: 'cliff-offset', type: 'range', min: sweep[0][0],
                            max: sweep[sweep.length - 1][0], step: sweep[1][0] - sweep[0][0], value: 0 }, ctl);
  var out = el('output', { for: 'cliff-offset' }, ctl);

  // --- byte strip ---------------------------------------------------------
  var W = 720, H = 132, x0 = 24, x1 = 696, top = 46, barH = 22;
  function x(b) { return x0 + b / (2 * d.line) * (x1 - x0); }
  var s = svg('svg', { viewBox: '0 0 ' + W + ' ' + H, role: 'img', class: 'cliff-strip' }, root);
  var desc = svg('title', {}, s);
  for (var i = 0; i < 4; i++)
    text('text', { x: x(i * d.window + d.window / 2), y: top - 8, class: 'cliff-muted', 'text-anchor': 'middle' }, s, 'window ' + i);
  [d.window, 3 * d.window].forEach(function (b) {
    svg('line', { x1: x(b), x2: x(b), y1: top - 4, y2: top + barH + 10, class: 'cliff-thin' }, s);
  });
  [0, d.line, 2 * d.line].forEach(function (b) {
    svg('line', { x1: x(b), x2: x(b), y1: top - 26, y2: top + barH + 10, class: 'cliff-heavy' }, s);
  });
  text('text', { x: x(d.line / 2), y: top - 30, class: 'cliff-strong', 'text-anchor': 'middle' }, s, 'cache line A');
  text('text', { x: x(1.5 * d.line), y: top - 30, class: 'cliff-strong', 'text-anchor': 'middle' }, s, 'cache line A + 64');
  [0, 32, 64, 96, 128].forEach(function (b) {
    text('text', { x: x(b), y: top + barH + 28, class: 'cliff-muted', 'text-anchor': 'middle' }, s, String(b));
  });
  text('text', { x: (x0 + x1) / 2, y: top + barH + 46, class: 'cliff-muted', 'text-anchor': 'middle' }, s,
       'byte offset from A (64-byte aligned)');

  var bar = svg('g', { class: 'cliff-bar' }, s);
  var unit = x(1) - x(0);
  d.instructions.forEach(function (ins) {
    var r = svg('rect', { x: x0 + ins[0] * unit + 0.5, y: top, width: ins[1] * unit - 1, height: barH, rx: 2 }, bar);
    text('title', {}, r, ins[2] + '  (' + ins[1] + ' byte' + (ins[1] > 1 ? 's' : '') + ', +' + ins[0] + ')');
  });

  var readout = el('p', { class: 'cliff-readout', 'aria-live': 'polite' }, root);

  // --- per-offset table: the side-by-side comparison ----------------------
  var wrap = el('div', { class: 'table-wrapper cliff-table' }, root);
  var table = el('table', {}, wrap);
  var rows = {};
  [['offset', 'offset'], ['windows', 'windows'], ['lines', 'lines'], ['ns', 'ns/call']].forEach(function (r) {
    var tr = el('tr', {}, table);
    var th = el('th', { scope: 'row' }, tr);
    th.textContent = r[1];
    rows[r[0]] = tr;
  });
  var cols = sweep.map(function (sv) {
    var n = sv[0], slow = sv[1] > split;
    var cells = [];
    var btn = el('button', { type: 'button', 'aria-label': 'Show offset ' + n }, el('td', {}, rows.offset));
    btn.textContent = n;
    btn.addEventListener('click', function () { input.value = n; update(); input.focus(); });
    cells.push(btn.parentNode);
    cells.push(el('td', {}, rows.windows)); cells[1].textContent = windows(n);
    cells.push(el('td', {}, rows.lines));   cells[2].textContent = lines(n);
    cells.push(el('td', { class: slow ? 'cliff-slow' : 'cliff-fast' }, rows.ns));
    cells[3].textContent = sv[1].toFixed(2);
    return cells;
  });

  var legend = el('p', { class: 'cliff-legend' }, root);
  legend.textContent = 'Thin lines are 32-byte DSB window boundaries; heavy lines are 64-byte cache line ' +
    'boundaries. Measured at 4-byte steps with ' + d.compiler + '; hover an instruction for its encoding.';

  function update() {
    var n = +input.value;
    var k = sweep.findIndex(function (sv) { return sv[0] === n; });
    var ns = sweep[k][1], slow = ns > split, w = windows(n), l = lines(n);
    out.textContent = n + ' bytes';
    bar.style.transform = 'translateX(' + (n * unit) + 'px)';
    bar.setAttribute('class', 'cliff-bar ' + (slow ? 'cliff-slow' : 'cliff-fast'));
    readout.innerHTML = '';
    readout.append('Bytes ' + n + ' to ' + (n + d.func_bytes - 1) + ': ' + w + ' DSB windows, ' +
                   l + ' cache line' + (l > 1 ? 's' : '') + ', ');
    var b = el('strong', { class: slow ? 'cliff-slow' : 'cliff-fast' }, readout);
    b.textContent = ns.toFixed(3) + ' ns/call';
    readout.append(slow ? ' (slow)' : ' (fast)');
    desc.textContent = 'work(), ' + d.func_bytes + ' bytes, placed at offset ' + n + ': ' + w +
      ' windows, ' + l + ' cache lines, ' + ns.toFixed(3) + ' ns per call';
    cols.forEach(function (cells, j) {
      cells.forEach(function (c) { c.classList.toggle('cliff-current', j === k); });
    });
    // Narrow screens scroll the table; keep the current column in view (horizontally only).
    var c = cols[k][0], head = rows.offset.firstChild.offsetWidth;
    if (c.offsetLeft < wrap.scrollLeft + head || c.offsetLeft + c.offsetWidth > wrap.scrollLeft + wrap.clientWidth)
      wrap.scrollLeft = c.offsetLeft - head - (wrap.clientWidth - head - c.offsetWidth) / 2;
  }
  input.addEventListener('input', update);
  update();

  // Swap: hide the static figure only once the widget exists.
  document.querySelectorAll('img[src*="' + root.dataset.replaces + '"]').forEach(function (img) {
    var p = img.closest('p');
    if (p) p.hidden = true;
  });
  root.classList.add('cliff-ready');
})();
