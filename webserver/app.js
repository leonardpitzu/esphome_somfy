// somfy web UI - the component-served frontend for a Somfy bridge node, an
// aligned copy of esphome_nice's (plus cover rows, which nice has no use for).
//
// Embedded into the firmware and served at /somfy/app.js; the stock dashboard
// is replaced by wiring `web_server: { version: 3, js_url: /somfy/app.js,
// css_url: /somfy/style.css }`. It renders the node's own entities live from
// the web_server event stream and adds a Backup & restore card. Plain script,
// no build step and no framework: a classic <script src> (js_url), so no imports.
//
// web_server REST contract this drives (verified against the 2026.11 source):
//   GET  /events                         SSE; each "state" event is one entity
//   POST /button/<name>/press
//   POST /cover/<name>/{open|close|stop}
//   POST /cover/<name>/set?position=<0..1>  (and ?tilt=<0..1>)
//   POST /switch/<name>/{toggle|turn_on|turn_off}
//   POST /number/<name>/set?value=<n>
//   POST /text/<name>/set?value=<s>
//   GET  /somfy/backup.csv               download every rolling code, slot and alias (CSV) (our handler)
//   POST /somfy/restore                  upload a backup body (our handler)
// The URL id is the entity NAME (url-encoded); the event "id" is "<domain>/<name>".
"use strict";
(function () {
  var rows = {};  // entity id -> { data, el, update(data) }

  function esc(s) {
    return String(s == null ? "" : s).replace(/[&<>"']/g, function (c) {
      return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c];
    });
  }
  // The event id is "<domain>/<name>"; everything after the first slash is the
  // name the REST routes match on.
  function controlName(d) {
    var i = d.id.indexOf("/");
    return i < 0 ? d.id : d.id.slice(i + 1);
  }
  function action(d, verb) {
    return "/" + d.domain + "/" + encodeURIComponent(controlName(d)) + "/" + verb;
  }
  function post(url) {
    return fetch(url, { method: "POST" }).catch(function (e) {
      note("Request failed: " + e);
    });
  }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  }

  // Three buckets so primary controls sit above config, config above
  // diagnostics - the same grouping the stock dashboard uses.
  var CATS = [
    { key: 0, title: null },
    { key: 1, title: "Configuration" },
    { key: 2, title: "Diagnostic" },
  ];
  var buckets = {};

  function bucketFor(cat) {
    var k = cat === 1 || cat === 2 ? cat : 0;
    return buckets[k];
  }

  // Build a row for one entity. Returns an update(data) that refreshes only the
  // readouts/inputs in place, so a re-render never steals focus from an input
  // the user is typing in (events fire on every state change).
  function makeRow(d) {
    var card = el("div", "card");
    var row = el("div", "row");
    card.appendChild(row);

    var name = el("div", "name");
    name.appendChild(el("span", null, d.name));
    row.appendChild(name);

    var state = el("span", "state");
    var update;

    if (d.domain === "button") {
      var b = el("button", null, "Press");
      b.onclick = function () { post(action(d, "press")); };
      row.appendChild(b);
      update = function () {};
    } else if (d.domain === "cover") {
      row.appendChild(state);
      ["open", "stop", "close"].forEach(function (verb) {
        var cb = el("button", verb === "stop" ? "ghost" : null, verb.charAt(0).toUpperCase() + verb.slice(1));
        cb.onclick = function () { post(action(rows[d.id].data, verb)); };
        row.appendChild(cb);
      });
      // Sliders only for what the cover reports (position, and tilt on Venetian
      // covers); the value is sent on release, in web_server's 0..1 scale.
      var sliders = {};
      ["position", "tilt"].forEach(function (key) {
        if (d[key] == null) return;
        var srow = el("div", "row");
        srow.appendChild(el("div", "name", key.charAt(0).toUpperCase() + key.slice(1)));
        var range = el("input");
        range.type = "range";
        range.min = 0;
        range.max = 100;
        range.onchange = function () {
          post(action(rows[d.id].data, "set") + "?" + key + "=" + range.value / 100);
        };
        srow.appendChild(range);
        card.appendChild(srow);
        sliders[key] = range;
      });
      update = function (x) {
        var text = x.state;
        if (x.position != null) text += " " + Math.round(x.position * 100) + "%";
        if (x.current_operation && x.current_operation !== "IDLE") text += " (" + x.current_operation.toLowerCase() + ")";
        state.textContent = text;
        Object.keys(sliders).forEach(function (key) {
          // Never move a slider the user is dragging.
          if (document.activeElement !== sliders[key] && x[key] != null) sliders[key].value = Math.round(x[key] * 100);
        });
      };
    } else if (d.domain === "switch") {
      row.appendChild(state);
      var sw = el("button", "ghost");
      sw.onclick = function () { post(action(rows[d.id].data, "toggle")); };
      row.appendChild(sw);
      update = function (x) {
        state.textContent = x.state;
        sw.textContent = x.value ? "Turn off" : "Turn on";
      };
    } else if (d.domain === "number" || d.domain === "text") {
      row.appendChild(state);
      var inp = el("input");
      inp.type = d.domain === "number" ? "number" : "text";
      if (d.domain === "number") {
        if (d.min != null) inp.min = d.min;
        if (d.max != null) inp.max = d.max;
        if (d.step != null) inp.step = d.step;
      }
      row.appendChild(inp);
      var set = el("button", null, "Set");
      set.onclick = function () {
        post(action(rows[d.id].data, "set") + "?value=" + encodeURIComponent(inp.value));
      };
      row.appendChild(set);
      update = function (x) {
        state.textContent = x.state;
        // Never clobber what the user is editing.
        if (document.activeElement !== inp) inp.value = x.value != null ? x.value : "";
      };
    } else {
      // sensor, text_sensor, binary_sensor and anything else: read-only state.
      row.appendChild(state);
      update = function (x) { state.textContent = x.state; };
    }
    update(d);
    return { el: card, update: update };
  }

  function onEntity(d) {
    var r = rows[d.id];
    if (!r) {
      r = makeRow(d);
      rows[d.id] = r;
      bucketFor(d.entity_category).appendChild(r.el);
    }
    r.data = d;
    r.update(d);
    revealBuckets();
  }

  function onHeader(d) {
    if (d.title) {
      document.title = d.title;
      document.getElementById("title").textContent = d.title;
    }
  }

  function revealBuckets() {
    CATS.forEach(function (c) {
      var wrap = document.getElementById("cat" + c.key);
      wrap.classList.toggle("hidden", !buckets[c.key].childNodes.length);
    });
  }

  function note(msg) {
    document.getElementById("restore-out").textContent = msg;
  }

  function setupBackup() {
    document.getElementById("restore-btn").onclick = function () {
      var f = document.getElementById("restore-file").files[0];
      if (!f) { note("Pick a backup file first."); return; }
      var r = new FileReader();
      r.onload = function () {
        fetch("/somfy/restore", {
          method: "POST",
          headers: { "Content-Type": "application/octet-stream" },
          body: r.result,
        }).then(function (x) { return x.text(); }).then(note)
          .catch(function (e) { note("Error: " + e); });
      };
      r.onerror = function () { note("Could not read the file."); };
      r.readAsText(f);
    };
  }

  function connect() {
    if (typeof EventSource === "undefined") {
      note("This browser has no EventSource; live state is unavailable.");
      return;
    }
    var off = document.getElementById("offline");
    var es = new EventSource("/events");
    es.addEventListener("state", function (ev) {
      off.classList.add("hidden");
      var d;
      try { d = JSON.parse(ev.data); } catch (_) { return; }
      if (d.id === undefined) onHeader(d); else onEntity(d);
    });
    es.addEventListener("ping", function () { off.classList.add("hidden"); });
    es.onerror = function () { off.classList.remove("hidden"); };  // EventSource auto-reconnects
  }

  function build() {
    var main = el("main");
    main.appendChild(el("h1")).id = "title";
    main.lastChild.textContent = "Somfy";

    var bk = el("div", "card");
    bk.innerHTML =
      '<h2 style="margin-top:0">Backup &amp; restore</h2>' +
      '<p class="hint">The file holds the io-homecontrol controller keys in clear: keep it private.</p>' +
      '<div class="row"><a href="/somfy/backup.csv" download>Download backup</a></div>' +
      '<div class="row"><input type="file" id="restore-file" accept=".csv,text/csv">' +
      '<button id="restore-btn">Upload &amp; restore</button></div>' +
      '<pre id="restore-out"></pre>';
    main.appendChild(bk);

    CATS.forEach(function (c) {
      var wrap = el("div", "hidden");
      wrap.id = "cat" + c.key;
      if (c.title) wrap.appendChild(el("h2", null, c.title));
      var body = el("div");
      wrap.appendChild(body);
      buckets[c.key] = body;
      main.appendChild(wrap);
    });

    var off = el("span", "offline hidden", "offline - reconnecting...");
    off.id = "offline";
    main.appendChild(off);

    document.body.appendChild(main);
  }

  function start() {
    build();
    setupBackup();
    connect();
  }
  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", start);
  } else {
    start();
  }
})();
