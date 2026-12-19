// somfy web UI - the component-served frontend for a Somfy bridge node, an
// aligned copy of esphome_nice's (plus cover rows, which nice has no use for).
//
// Embedded into the firmware and served at /somfy/app.js; the stock dashboard
// is replaced by wiring `web_server: { version: 3, js_url: /somfy/app.js,
// css_url: /somfy/style.css }`. It renders the node's own entities live from
// the web_server event stream and adds a Remotes card (the slots: create,
// pair, link physical remotes, tune) and a Backup & restore card. Plain script,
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
//   GET  /somfy/slots                    every slot bank as JSON (our handler)
//   POST /somfy/slot?bank=&slot=&action= create|update|delete|prog|open|close|stop|my|link|unlink
//   POST /somfy/reboot                   so new or renamed slots reach Home Assistant
//   GET  /somfy/backup.csv               download every slot and rolling code (CSV) (our handler)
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

  // ----- Remotes (slots) -----
  // The list is re-read every few seconds, but never while a form is open or
  // a field has focus, so typing is not lost.
  var SLOTS_POLL_MS = 4000;
  var slotsData = null;
  var openForm = null;  // "bank/slot/kind" of the form on screen, or null

  function slotsNote(msg) {
    document.getElementById("slots-out").textContent = msg || "";
  }
  function qs(params) {
    return Object.keys(params).filter(function (k) { return params[k] !== undefined; })
      .map(function (k) { return encodeURIComponent(k) + "=" + encodeURIComponent(params[k]); }).join("&");
  }
  function slotAction(params, done) {
    return fetch("/somfy/slot?" + qs(params), { method: "POST" })
      .then(function (x) { return x.text().then(function (t) { return { ok: x.ok, text: t }; }); })
      .then(function (r) {
        slotsNote(r.ok ? params.action + " slot " + (Number(params.slot) + 1) + ": ok" : "Refused: " + r.text);
        // A refused form stays as typed; a done one is re-read from the node.
        if (!r.ok) return;
        if (done) done();
        loadSlots(true);
      })
      .catch(function (e) { slotsNote("Request failed: " + e); });
  }
  function loadSlots(force) {
    var card = document.getElementById("slots");
    if (!force && (openForm || card.contains(document.activeElement))) return;
    fetch("/somfy/slots").then(function (x) {
      if (!x.ok) throw new Error("HTTP " + x.status);
      return x.json();
    }).then(function (d) {
      slotsData = d;
      if (force || !openForm) renderSlots();
    }).catch(function (e) { slotsNote("Could not read the slots: " + e); });
  }
  function seconds(ms) { return Math.round(ms / 100) / 10; }
  function field(label, name, value, type, hint) {
    var t = type || "text";
    return '<label class="fld"><span>' + esc(label) + '</span><input name="' + esc(name) + '" type="' + t +
      '" value="' + esc(value == null ? "" : value) + '"' + (t === "number" ? ' step="any"' : "") +
      (hint ? ' placeholder="' + esc(hint) + '"' : "") + "></label>";
  }
  function check(label, name, on) {
    return '<label class="fld"><span>' + esc(label) + '</span><input name="' + esc(name) +
      '" type="checkbox"' + (on ? " checked" : "") + "></label>";
  }
  // Cover types, as Home Assistant device classes (somfy_record.h CoverType).
  var COVER_TYPES = ["shutter", "awning", "blind", "curtain", "shade", "garage", "gate", "door", "window"];
  function typeSelect(current) {
    var h = '<label class="fld"><span>Type</span><select name="cover_type">';
    COVER_TYPES.forEach(function (t) {
      h += '<option value="' + t + '"' + (t === current ? " selected" : "") + ">" + t + "</option>";
    });
    return h + "</select></label>";
  }
  // The form fields shared by create and edit; times in seconds on screen.
  function formFields(bank, s) {
    var h = field("Name (entity)", "label", s ? s.label : "", "text", "e.g. Patio Door") +
      typeSelect(s && s.cover_type ? s.cover_type : "shutter") +
      field("Open time, s", "open_s", s ? seconds(s.open_ms) : 30, "number") +
      field("Close time, s", "close_s", s ? seconds(s.close_ms) : 30, "number") +
      field("Repeats", "repeat", s ? s.repeat : 4, "number") +
      field("Next rolling code", "counter", "", "number", s && s.counter != null ? "now " + s.counter + ", blank keeps it" : "blank: keep or start at 1");
    if (bank.iohc) {
      h += field("MY position, %", "my_pct", s && s.my_bp != null ? s.my_bp / 100 : "", "number", "blank: none") +
        check("Venetian", "venetian", s && s.venetian) +
        field("Tilt steps", "tilt_steps", s ? s.tilt_steps : 12, "number") +
        check("Tilt inverted", "tilt_inverted", s && s.tilt_inverted) +
        field("MY tilt step", "my_tilt_step", s ? s.my_tilt_step : 6, "number");
    }
    return h;
  }
  function readForm(form, bank) {
    var v = function (n) { var e = form.elements[n]; return e ? e.value.trim() : ""; };
    var p = {
      label: v("label"),
      cover_type: v("cover_type") || undefined,
      open_ms: v("open_s") === "" ? undefined : String(Math.round(parseFloat(v("open_s")) * 1000)),
      close_ms: v("close_s") === "" ? undefined : String(Math.round(parseFloat(v("close_s")) * 1000)),
      repeat: v("repeat") === "" ? undefined : v("repeat"),
      counter: v("counter") === "" ? undefined : v("counter"),
    };
    if (bank.iohc) {
      p.my_bp = v("my_pct") === "" ? "" : String(Math.round(parseFloat(v("my_pct")) * 100));
      p.venetian = form.elements.venetian.checked ? "1" : "0";
      p.tilt_steps = v("tilt_steps");
      p.tilt_inverted = form.elements.tilt_inverted.checked ? "1" : "0";
      p.my_tilt_step = v("my_tilt_step");
    }
    return p;
  }
  function slotRow(bank, s) {
    var card = el("div", "slot");
    var key = bank.bank + "/" + s.slot;
    var head = el("div", "row");
    var name = el("div", "name");
    card.appendChild(head);
    head.appendChild(name);
    var base = { bank: bank.bank, slot: String(s.slot) };
    function act(action, extra, done) {
      var p = Object.assign({}, base, extra || {});
      p.action = action;
      return slotAction(p, done);
    }
    function button(text, cls, fn) {
      var b = el("button", cls, text);
      b.onclick = fn;
      head.appendChild(b);
      return b;
    }
    if (s.state === "broken") {
      name.innerHTML = "<b>" + (s.slot + 1) + ".</b> unreadable record <small>left untouched; delete it to reuse the slot</small>";
      button("Delete", "ghost", function () {
        if (confirm("Delete the unreadable record in slot " + (s.slot + 1) + "?")) act("delete");
      });
      return card;
    }
    if (s.state === "empty") {
      name.innerHTML = "<b>" + (s.slot + 1) + ".</b> <span class=\"muted\">empty</span>";
      button("New remote", "ghost", function () {
        openForm = openForm === key + "/new" ? null : key + "/new";
        renderSlots();
      });
      if (openForm === key + "/new") {
        var f = el("form", "slotform");
        var extra = field("Remote id (hex)", "remote_id", "", "text", "blank: generate a new one");
        if (bank.iohc) {
          extra += '<label class="fld"><span>Protocol</span><select name="protocol"><option value="1w">1W</option>' +
            '<option value="2w">2W (untested)</option></select></label>' +
            field("System key (2W, 32 hex)", "encryption_key", "", "text", "1W: blank generates one") +
            field("Motor node id (2W, hex)", "target_node", "", "text");
        }
        f.innerHTML = formFields(bank, null) + extra +
          '<div class="row"><button type="submit">Create</button><button type="button" class="ghost">Cancel</button></div>';
        f.onsubmit = function (ev) {
          ev.preventDefault();
          var p = readForm(f, bank);
          p.remote_id = f.elements.remote_id.value.trim() || undefined;
          if (bank.iohc) {
            p.protocol = f.elements.protocol.value;
            p.encryption_key = f.elements.encryption_key.value.trim() || undefined;
            p.target_node = f.elements.target_node.value.trim() || undefined;
          }
          act("create", p, function () { openForm = null; });
        };
        f.querySelector("button.ghost").onclick = function () { openForm = null; renderSlots(); };
        card.appendChild(f);
      }
      return card;
    }
    var state = s.operation !== "idle" ? s.operation : Math.round(s.position * 100) + "%";
    name.innerHTML = "<b>" + (s.slot + 1) + ". " + esc(s.label) + "</b>" +
      (s.registered ? "" : ' <span class="warn">reboot to show in HA</span>') +
      "<small>" + (s.cover_type && s.cover_type !== "shutter" ? esc(s.cover_type) + " - " : "") +
      esc(s.protocol.toUpperCase()) + " remote " + esc(s.id) + " - next code " +
      esc(s.counter == null ? "unreadable" : s.counter) + " - " + esc(state) + "</small>";
    ["open", "stop", "close"].forEach(function (verb) {
      button(verb.charAt(0).toUpperCase() + verb.slice(1), verb === "stop" ? "ghost" : null, function () { act(verb); });
    });
    if (bank.iohc) button("MY", "ghost", function () { act("my"); });
    button("PROG", "ghost", function () {
      var msg = bank.iohc
        ? "Pair this remote: put the motor in pairing mode first (see its manual). Send PROG now?"
        : "Pair this remote: hold PROG on a remote already paired with the motor until it jogs, then send. Send PROG now?";
      if (confirm(msg)) act("prog");
    });
    button("Edit", "ghost", function () {
      openForm = openForm === key + "/edit" ? null : key + "/edit";
      renderSlots();
    });

    var rem = el("div", "row remotes");
    rem.appendChild(el("span", "muted", s.remotes.length ? "Follows:" : "Follows no physical remote"));
    s.remotes.forEach(function (r) {
      var chip = el("span", "chip", r + " ");
      var x = el("a", null, "x");
      x.href = "#";
      x.title = "Unlink";
      x.onclick = function (ev) { ev.preventDefault(); act("unlink", { remote: r }); };
      chip.appendChild(x);
      rem.appendChild(chip);
    });
    card.appendChild(rem);

    if (openForm === key + "/edit") {
      var f = el("form", "slotform");
      f.innerHTML = formFields(bank, s) +
        field("Link a remote (hex)", "link", "", "text", "or pick one under Heard") +
        '<div class="row"><button type="submit">Save</button><button type="button" class="ghost" data-x="link">Link</button>' +
        '<button type="button" class="ghost" data-x="cancel">Cancel</button><button type="button" class="ghost danger" data-x="delete">Delete</button></div>';
      f.onsubmit = function (ev) {
        ev.preventDefault();
        act("update", readForm(f, bank), function () { openForm = null; });
      };
      f.querySelector('[data-x="link"]').onclick = function () {
        var r = f.elements.link.value.trim();
        if (r) act("link", { remote: r });
      };
      f.querySelector('[data-x="cancel"]').onclick = function () { openForm = null; renderSlots(); };
      f.querySelector('[data-x="delete"]').onclick = function () {
        if (confirm("Delete " + s.label + "? The motor stays paired with remote " + s.id +
            "; the counter is kept, so restoring a backup brings it back.")) {
          act("delete", null, function () { openForm = null; });
        }
      };
      card.appendChild(f);
    }
    return card;
  }
  function heardList(bank) {
    var wrap = el("div", "heard");
    wrap.appendChild(el("h3", null, "Heard lately (" + bank.bank.toUpperCase() + ")"));
    if (!bank.heard.length) {
      wrap.appendChild(el("p", "hint", "Press a button on a physical remote; it shows up here."));
      return wrap;
    }
    var used = bank.slots.filter(function (s) { return s.state === "used"; });
    bank.heard.forEach(function (h) {
      var row = el("div", "row");
      row.appendChild(el("div", "name", h.id + "  " + h.command + "  " + h.age_s + " s ago"));
      if (used.length) {
        var sel = el("select");
        used.forEach(function (s) {
          var o = el("option", null, (s.slot + 1) + ". " + s.label);
          o.value = s.slot;
          sel.appendChild(o);
        });
        row.appendChild(sel);
        var b = el("button", "ghost", "Link");
        b.onclick = function () {
          slotAction({ bank: bank.bank, slot: sel.value, action: "link", remote: h.id });
        };
        row.appendChild(b);
      }
      wrap.appendChild(row);
    });
    return wrap;
  }
  function renderSlots() {
    var list = document.getElementById("slots-list");
    list.textContent = "";
    if (!slotsData) return;
    document.getElementById("reboot-banner").classList.toggle("hidden", !slotsData.reboot_needed);
    slotsData.banks.forEach(function (bank) {
      if (slotsData.banks.length > 1) list.appendChild(el("h3", null, bank.bank.toUpperCase()));
      bank.slots.forEach(function (s) { list.appendChild(slotRow(bank, s)); });
      list.appendChild(heardList(bank));
    });
  }
  function setupSlots() {
    document.getElementById("reboot-btn").onclick = function () {
      if (!confirm("Reboot the node now? Covers stop for a few seconds.")) return;
      fetch("/somfy/reboot", { method: "POST" }).then(function () {
        slotsNote("Rebooting...");
      }).catch(function (e) { slotsNote("Request failed: " + e); });
    };
    loadSlots(true);
    setInterval(function () { loadSlots(false); }, SLOTS_POLL_MS);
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

    var sl = el("div", "card");
    sl.id = "slots";
    sl.innerHTML =
      '<h2 style="margin-top:0">Remotes</h2>' +
      '<div id="reboot-banner" class="row banner hidden"><span class="name">Reboot to bring new, renamed or ' +
      'deleted remotes to Home Assistant.</span><button id="reboot-btn">Reboot</button></div>' +
      '<div id="slots-list"></div>' +
      '<pre id="slots-out"></pre>';
    main.appendChild(sl);

    var bk = el("div", "card");
    bk.innerHTML =
      '<h2 style="margin-top:0">Backup &amp; restore</h2>' +
      '<p class="hint">The file holds the io-homecontrol keys in clear: keep it private. ' +
      'A restore never moves a rolling code back.</p>' +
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
    setupSlots();
    setupBackup();
    connect();
  }
  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", start);
  } else {
    start();
  }
})();
