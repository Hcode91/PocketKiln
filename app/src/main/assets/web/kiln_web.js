// PocketKiln - put at the top of an Electron game's page (a desktop HTML5 game run in a web view): what Electron's
// preload gave the page, touches as a mouse (with hover and drags, which a web view doesn't give a page from touches),
// the game's keyboard shortcuts on a small key bar, and the game's localStorage kept in PocketKiln's save folder.
// SPDX-License-Identifier: MIT
(function () {
    'use strict';
    var host = window.KilnHost;

    // ---- Electron's preload: what the game's page calls
    window.electronAPI = window.electronAPI || {
        toggleFullscreen: function () { return Promise.resolve(); }
    };

    // ---- saves: localStorage, mirrored to the save folder (restored when the web view's own copy is gone)
    var timer = 0, idb = {};
    try {
        var saved = host ? host.loadStorage() : '';
        if (saved) {
            var o = JSON.parse(saved), put = window.localStorage.length === 0;
            for (var k in o) if (Object.prototype.hasOwnProperty.call(o, k)) {
                if (k.indexOf('@idb:') === 0) idb[k] = o[k];
                else if (put) window.localStorage.setItem(k, o[k]);
            }
        }
    } catch (e) { }
    function flush() {
        timer = 0;
        if (!host) return;
        try {
            var o = Object.assign({}, idb);
            for (var i = 0; i < localStorage.length; i++) { var key = localStorage.key(i); o[key] = localStorage.getItem(key); }
            host.saveStorage(JSON.stringify(o));
        } catch (e) { }
    }
    function later() { if (!timer) timer = setTimeout(flush, 1500); }
    ['setItem', 'removeItem', 'clear'].forEach(function (m) {
        var f = Storage.prototype[m];
        Storage.prototype[m] = function () { var r = f.apply(this, arguments); if (this === window.localStorage) later(); return r; };
    });
    document.addEventListener('visibilitychange', function () { if (document.hidden) flush(); });
    window.addEventListener('pagehide', flush);
    window.kilnFlush = flush;

    // a Construct game's saves are in IndexedDB (written from a worker, so they're looked at now and then): copied into
    // the same file, as "@idb:<database>". start.html puts them back.
    function copyDatabases() {
        if (!host || !window.indexedDB || !indexedDB.databases) return;
        indexedDB.databases().then(function (list) {
            list.filter(function (d) { return /^c3-localstorage-/.test(d.name); }).forEach(function (d) {
                var q = indexedDB.open(d.name);
                q.onsuccess = function () {
                    var db = q.result, store = db.objectStoreNames[0], entries = [];
                    if (!store) { db.close(); return; }
                    var c = db.transaction(store).objectStore(store).openCursor();
                    c.onerror = function () { db.close(); };
                    c.onsuccess = function () {
                        var at = c.result;
                        if (at) { entries.push([at.key, at.value]); at.continue(); return; }
                        var copy = JSON.stringify({ version: db.version, store: store, entries: entries });
                        db.close();
                        if (entries.length && idb['@idb:' + d.name] !== copy) { idb['@idb:' + d.name] = copy; flush(); }
                    };
                };
            });
        }, function () { });
    }
    setInterval(copyDatabases, 3000);

    // ---- touches as a mouse: one finger moves, presses, drags and hovers; text boxes keep their own touches
    var over = null, downAt = null, moved = false, pressed = null;
    function mouse(type, el, t, extra) {
        if (!el) return;
        var ev = new MouseEvent(type, Object.assign({
            bubbles: type !== 'mouseenter' && type !== 'mouseleave', cancelable: true, view: window, detail: type === 'click' ? 1 : 0,
            clientX: t.clientX, clientY: t.clientY, screenX: t.screenX, screenY: t.screenY, button: 0,
            buttons: (type === 'mouseup' || type === 'click') ? 0 : (downAt ? 1 : 0)
        }, extra || {}));
        el.dispatchEvent(ev);
    }
    function chain(el) { var a = []; for (; el; el = el.parentElement) a.push(el); return a; }
    function hover(el, t) {
        if (el === over) return;
        var old = chain(over), now = chain(el);
        if (over) mouse('mouseout', over, t, { relatedTarget: el });
        old.filter(function (x) { return now.indexOf(x) < 0; }).forEach(function (x) { mouse('mouseleave', x, t, { relatedTarget: el }); });
        if (el) mouse('mouseover', el, t, { relatedTarget: over });
        now.filter(function (x) { return old.indexOf(x) < 0; }).reverse().forEach(function (x) { mouse('mouseenter', x, t, { relatedTarget: over }); });
        over = el;
    }
    function typing(el) { return el && (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.isContentEditable); }
    function at(t) { return document.elementFromPoint(t.clientX, t.clientY); }
    document.addEventListener('touchstart', function (e) {
        if (e.touches.length !== 1 || typing(e.target) || (e.target.closest && e.target.closest('#kiln-keys'))) return;
        e.preventDefault();
        var t = e.touches[0], el = at(t);
        downAt = { x: t.clientX, y: t.clientY };
        moved = false;
        hover(el, t);
        mouse('mousemove', el, t);
        pressed = el;
        mouse('mousedown', el, t);
    }, { passive: false, capture: true });
    document.addEventListener('touchmove', function (e) {
        if (!downAt) return;
        e.preventDefault();
        var t = e.touches[0], el = at(t);
        if (Math.abs(t.clientX - downAt.x) > 8 || Math.abs(t.clientY - downAt.y) > 8) moved = true;
        hover(el, t);
        mouse('mousemove', el || document.body, t);
    }, { passive: false, capture: true });
    function end(e) {
        if (!downAt) return;
        e.preventDefault();
        var t = e.changedTouches[0], el = at(t) || document.body;
        mouse('mouseup', el, t);
        if (!moved || el === pressed) mouse('click', el, t);
        downAt = null;
        pressed = null;
    }
    document.addEventListener('touchend', end, { passive: false, capture: true });
    document.addEventListener('touchcancel', end, { passive: false, capture: true });

    // ---- the game's keyboard shortcuts on a key bar (KilnKeys: [[label, key], ...], set by the player)
    var NUMBERS = { ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Escape: 27, Enter: 13, Shift: 16, Control: 17, Alt: 18, Tab: 9, Backspace: 8, ' ': 32 };
    window.kilnKey = function (key, down) {
        var code = key.length === 1 ? 'Key' + key.toUpperCase() : key === ' ' ? 'Space' : key;
        var target = document.activeElement && document.activeElement !== document.body ? document.activeElement : window;
        var ev = new KeyboardEvent(down ? 'keydown' : 'keyup', { key: key, code: code, bubbles: true, cancelable: true,
            shiftKey: key === 'Shift' && down });
        // (the old numbers, which a made event has as 0 and Construct goes by)
        var n = NUMBERS[key] || (key.length === 1 ? key.toUpperCase().charCodeAt(0) : 0);
        ['keyCode', 'which'].forEach(function (p) { Object.defineProperty(ev, p, { get: function () { return n; } }); });
        target.dispatchEvent(ev);
    };
    function keyBar() {
        var keys = window.KilnKeys;
        if (!keys || !keys.length || document.getElementById('kiln-keys')) return;
        var bar = document.createElement('div');
        bar.id = 'kiln-keys';
        bar.style.cssText = 'position:fixed;right:4px;top:4px;z-index:2147483647;display:flex;gap:4px;font:600 12px sans-serif;' +
            'user-select:none;-webkit-user-select:none;touch-action:none';
        var open = false, items = [];
        function btn(label, fn) {
            var b = document.createElement('div');
            b.textContent = label;
            b.style.cssText = 'padding:6px 9px;border-radius:6px;background:rgba(0,0,0,.55);color:#fff;border:1px solid rgba(255,255,255,.35)';
            b.addEventListener('touchstart', function (e) { e.preventDefault(); e.stopPropagation(); b.style.background = 'rgba(80,80,80,.8)'; fn(true); }, { passive: false });
            b.addEventListener('touchend', function (e) { e.preventDefault(); e.stopPropagation(); b.style.background = 'rgba(0,0,0,.55)'; fn(false); }, { passive: false });
            return b;
        }
        keys.forEach(function (k) {
            var b = btn(k[0], function (down) { kilnKey(k[1], down); });
            b.style.display = 'none';
            items.push(b);
            bar.appendChild(b);
        });
        bar.appendChild(btn('\u2328', function (down) {
            if (!down) return;
            open = !open;
            items.forEach(function (b) { b.style.display = open ? '' : 'none'; });
        }));
        document.body.appendChild(bar);
    }
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', keyBar); else keyBar();
})();
