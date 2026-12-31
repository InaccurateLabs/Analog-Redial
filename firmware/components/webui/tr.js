/* tr.js -- translates the web pages in the browser.
 *
 * The board always sends its pages in English. When a language other than
 * English is chosen and its file is on the board, every page also loads this
 * script, which fetches the dictionary (/static/lang.json: English text ->
 * translated text) and swaps the text in place. The board spends no memory on
 * it, and a string with no translation simply stays English.
 *
 * What is looked up (the "key"), in this order:
 *   1. A whole element whose content is text with simple inline markup
 *      (a, b, strong, em, code, span...): the markup becomes numbered tags, so
 *      a translation can reorder it:  "Dial <1>211</1> to leave a message".
 *      <code>, <kbd> and anything with class "v" are values, not words: they
 *      appear as <1/> and are never translated. So does a piece of a sentence
 *      that has an id, since a page script fills it in. A sentence like this with no translation
 *      stays English as a whole.
 *   2. Otherwise each piece of text on its own.
 * In both, white space is collapsed, the board's name and address become
 * {name} and {host}, and every number becomes {0}, {1}... unless the exact
 * text has an entry of its own ("1 line"). A number that is part of a name
 * (ESP32, J10, I2C) is left alone.
 *
 * Not translated: <script>, <style>, <textarea>, <pre>, anything inside an
 * element with the attribute data-notr, <option>s without a value attribute and
 * named submit buttons (the browser would send the translated text to the board).
 * A <textarea data-trv> holds a text of ours the user hasn't changed: that one is
 * translated. With data-trv="lines" each line is looked up on its own (the built-in
 * phrase lists on the Games page). A line of recent activity is looked up in two parts, how long ago
 * ("{0}h ago: {1}") and what happened.
 *
 * For translators: localStorage.trdebug = "1" (the Language card has a switch)
 * collects every text that had no translation, across pages, and shows a
 * button to copy them. firmware/bringup/i18n_tool.py uses the same list.
 */
(function () {
  'use strict';
  var D = null, busy = false, miss = {}, missN = 0, made = {};
  var SKIP = { SCRIPT: 1, STYLE: 1, TEXTAREA: 1, PRE: 1, NOSCRIPT: 1, SVG: 1, svg: 1 };
  var INL = { A: 1, B: 1, STRONG: 1, EM: 1, I: 1, CODE: 1, KBD: 1, SPAN: 1, SMALL: 1, U: 1, SUP: 1, SUB: 1, ABBR: 1, MARK: 1 };
  var ATTRS = ['title', 'placeholder', 'aria-label'];
  var NUM = /(^|[^A-Za-z0-9.<\/]|[^<]\/|(?:^|[^A-Za-z0-9])v)(\d+(?:[.,:]\d+)*(?:-(?:alpha|beta|rc)\.\d+)?)/g;
  var debug = false;
  try { debug = localStorage.getItem('trdebug') === '1'; } catch (e) {}
  var vars = [];
  (function () {
    var m = document.querySelector('meta[name="trvars"]');
    if (!m) return;
    (m.getAttribute('content') || '').split(';').forEach(function (kv) {
      var i = kv.indexOf('=');
      if (i > 0 && kv.length - i - 1 >= 3) vars.push([kv.slice(0, i), kv.slice(i + 1)]);
    });
    var sv = document.getElementById('voip_server_input');   /* the VoIP page's setup steps name the server */
    if (sv && sv.value.length >= 3) vars.push(['server', sv.value]);
    vars.sort(function (a, b) { return b[1].length - a[1].length; });   /* host before name */
  })();

  function show() { var h = document.getElementById('trh'); if (h) h.parentNode.removeChild(h); }
  var showTimer = setTimeout(show, 1500);   /* never leave the page hidden */

  function norm(s) { return s.replace(/\s+/g, ' ').trim(); }
  function opaque(el) { return el.tagName === 'CODE' || el.tagName === 'KBD' || !!el.id || (el.classList && el.classList.contains('v')); }

  /* The translation of normalized text s, or null. */
  function look(s) {
    if (!s || made[s] || !/[A-Za-z]{2}/.test(s)) return null;
    var t = D[s];
    if (typeof t === 'string') { if (t) made[t] = 1; return t || null; }
    /* Numbers become {0}, {1}...; a number that is part of a name (ESP32, J10, I2C) stays, a version (v1.6.0) goes. */
    var sub = {}, n = 0, hit = function (k) {
      var t = D[k];
      if (typeof t !== 'string' || !t) return null;
      t = t.replace(/\{(\w+)\}/g, function (all, i) { return sub[i] !== undefined ? sub[i] : all; });
      made[t] = 1;
      return t;
    };
    var k = s.replace(NUM, function (all, pre, num) { sub[n] = num; return pre + '{' + (n++) + '}'; });
    if (k !== s && (t = hit(k)) !== null) return t;
    var kv = k;
    vars.forEach(function (v) {
      if (kv.indexOf(v[1]) >= 0) { kv = kv.split(v[1]).join('{' + v[0] + '}'); sub[v[0]] = v[1]; }
    });
    if (kv !== k) { if ((t = hit(kv)) !== null) return t; k = kv; }
    var ago = /^(\d+)([smh]) ago: (.+)$/.exec(s), at = ago && D['{0}' + ago[2] + ' ago: {1}'];
    if (at) {
      t = look(ago[3]);
      t = at.replace('{0}', ago[1]).replace('{1}', function () { return t === null ? ago[3] : t; });
      made[t] = 1;
      return t;
    }
    if (debug && !miss[k] && /[A-Za-z]{2}/.test(k.replace(/\{\w+\}|<\/?\d+\/?>/g, ''))) { miss[k] = 1; missN++; }
    return null;
  }

  function trText(node) {
    var raw = node.nodeValue, s = norm(raw);
    var t = look(s);
    if (t === null || t === s) return;
    node.nodeValue = raw.match(/^\s*/)[0] + t + raw.match(/\s*$/)[0];
  }

  /* Text with simple inline markup, as one sentence. True if el was handled. */
  function trMixed(el) {
    var kids = el.childNodes, i, c, hasText = false, els = [], key = '';
    if (!el.children.length || el.children.length > 12) return false;
    for (i = 0; i < kids.length; i++) {
      c = kids[i];
      if (c.nodeType === 3) { if (/[A-Za-z]{2}/.test(c.nodeValue)) hasText = true; key += c.nodeValue; }
      else if (c.nodeType === 1) {
        if (c.tagName === 'BR') { key += '<br>'; continue; }
        if (!INL[c.tagName] || c.children.length || c.hasAttribute('data-notr')) return false;
        els.push(c);
        key += opaque(c) ? '<' + els.length + '/>' : '<' + els.length + '>' + c.textContent + '</' + els.length + '>';
      } else if (c.nodeType !== 8) return false;
    }
    if (!hasText || !els.length || key.length > 900) return false;
    var t = look(norm(key));
    if (t === null) { for (i = 0; i < els.length; i++) trAttrs(els[i]); return true; }
    var frag = document.createDocumentFragment(), re = /<(\d+)\/>|<(\d+)>([\s\S]*?)<\/\2>|<br>/g, last = 0, m, used = {};
    while ((m = re.exec(t))) {
      if (m.index > last) frag.appendChild(document.createTextNode(t.slice(last, m.index)));
      last = re.lastIndex;
      if (m[0] === '<br>') { frag.appendChild(document.createElement('br')); continue; }
      var n = +(m[1] || m[2]), e = els[n - 1];
      if (!e || used[n]) continue;
      used[n] = 1;
      if (m[2] && m[3] !== e.textContent) { e.textContent = m[3]; made[norm(m[3])] = 1; }
      trAttrs(e);
      frag.appendChild(e);
    }
    if (last < t.length) frag.appendChild(document.createTextNode(t.slice(last)));
    for (i = 0; i < els.length; i++) if (!used[i + 1]) return true;   /* a bad translation drops nothing: keep English */
    while (el.firstChild) el.removeChild(el.firstChild);
    el.appendChild(frag);
    return true;
  }

  function trAttrs(el) {
    for (var i = 0; i < ATTRS.length; i++) {
      var v = el.getAttribute(ATTRS[i]);
      if (v) { var t = look(norm(v)); if (t !== null) el.setAttribute(ATTRS[i], t); }
    }
    if (el.tagName === 'INPUT' && /^(submit|button|reset)$/i.test(el.type) && !el.name && el.value) {
      var tv = look(norm(el.value));
      if (tv !== null) el.value = tv;
    }
  }

  function walk(node) {
    if (node.nodeType === 3) { trText(node); return; }
    if (node.nodeType === 1 && node.tagName === 'TEXTAREA' && node.hasAttribute('data-trv')) {
      var v;
      if (node.getAttribute('data-trv') === 'lines') {   /* a list, one entry to a line: all of it or nothing */
        v = node.value.trim().split('\n').map(function (l) { return look(norm(l)); });
        v = v.indexOf(null) < 0 ? v.join('\n') : null;
        var note = document.getElementById(node.id.replace('phr', 'phn'));
        if (v !== null && note && note !== node) note.hidden = false;
      } else v = look(norm(node.value));
      if (v !== null) node.value = node.defaultValue = v;
    }
    if (node.nodeType !== 1 || SKIP[node.tagName] || node.hasAttribute('data-notr')) return;
    if (node.tagName === 'OPTION' && !node.hasAttribute('value')) return;
    trAttrs(node);
    if (node.tagName === 'CODE' || node.tagName === 'KBD' || (node.classList && node.classList.contains('v'))) return;
    if (trMixed(node)) return;
    for (var c = node.firstChild, next; c; c = next) { next = c.nextSibling; walk(c); }
  }

  function run(nodes) {
    busy = true;
    try { for (var i = 0; i < nodes.length; i++) if (nodes[i].isConnected !== false) walk(nodes[i]); }
    catch (e) { if (window.console) console.warn('tr.js', e); }
    if (obs) obs.takeRecords();
    busy = false;
    if (debug) saveMiss();
  }

  function saveMiss() {
    if (!missN) return;
    try {
      var all = JSON.parse(localStorage.getItem('trmiss') || '{}'), k;
      for (k in miss) all[k] = 1;
      localStorage.setItem('trmiss', JSON.stringify(all));
      missN = 0;
      var b = document.getElementById('trmissbtn'), n = Object.keys(all).length;
      if (!b) {
        b = document.createElement('button');
        b.id = 'trmissbtn'; b.type = 'button'; b.setAttribute('data-notr', '');
        b.style.cssText = 'position:fixed;right:8px;bottom:8px;z-index:9999;font-size:12px;opacity:.85';
        b.onclick = function () {
          var txt = JSON.stringify(JSON.parse(localStorage.getItem('trmiss') || '{}'), null, 1);
          var done = function () { b.textContent = 'copied'; };
          if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(txt).then(done, function () { window.prompt('Copy', txt); });
          else window.prompt('Copy', txt);
        };
        document.body.appendChild(b);
      }
      b.textContent = n + ' untranslated: copy';
    } catch (e) {}
  }

  var obs = null;
  function start() {
    var parts = document.title.split(' \u00b7 ');
    document.title = parts.map(function (p) { var t = look(norm(p)); return t === null ? p : t; }).join(' \u00b7 ');
    run([document.body]);
    /* The "more detail" of a folded hint is in the style sheet. */
    var css = '';
    [['more detail', '', '25be'], ['less detail', '[open]', '25b4']].forEach(function (d) {
      var t = look(d[0]);
      if (t !== null) css += 'details.hint-detail' + d[1] + ' > summary::before{content:"' + t.replace(/["\\<]/g, '') + ' \\' + d[2] + '"}';
    });
    if (css) { var st = document.createElement('style'); st.textContent = css; document.head.appendChild(st); }
    clearTimeout(showTimer); show();
    obs = new MutationObserver(function (recs) {
      if (busy) return;
      var todo = [];
      recs.forEach(function (r) {
        if (r.type === 'characterData') todo.push(r.target);
        else for (var i = 0; i < r.addedNodes.length; i++) todo.push(r.addedNodes[i]);
      });
      if (todo.length) run(todo);
    });
    obs.observe(document.body, { childList: true, subtree: true, characterData: true });
    ['alert', 'confirm', 'prompt'].forEach(function (f) {
      var orig = window[f];
      window[f] = function (msg, def) {
        var t = typeof msg === 'string' ? look(norm(msg)) : null;
        return orig.call(window, t === null ? msg : t, def);
      };
    });
  }

  function load() {
    if (window.__trDict) {   /* i18n_tool.py: a page saved to disk, with the dictionary handed in */
      D = window.__trDict; debug = true;
      start();
      window.__trMiss = miss;
      return;
    }
    fetch('/static/lang.json', { cache: 'no-cache' }).then(function (r) {
      if (!r.ok) throw new Error(r.status);
      return r.json();
    }).then(function (j) {
      D = j.strings || j;
      start();
    }).catch(function () {
      if (debug) { D = {}; start(); } else { clearTimeout(showTimer); show(); }
    });
  }
  if (document.body) load(); else document.addEventListener('DOMContentLoaded', load);
})();
