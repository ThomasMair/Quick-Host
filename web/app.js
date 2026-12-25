"use strict";

const $ = (id) => document.getElementById(id);

// Baut ein Element: el("button", {class: "x", onclick: f}, "Text", kind)
function el(tag, props, ...children) {
  const node = document.createElement(tag);
  for (const [k, v] of Object.entries(props || {})) {
    if (v === undefined || v === false) continue;
    if (k.startsWith("on")) node.addEventListener(k.slice(2), v);
    else node.setAttribute(k, v === true ? "" : v);
  }
  node.append(...children.filter((c) => c !== null && c !== undefined && c !== ""));
  return node;
}

function icon(name) {
  const ns = "http://www.w3.org/2000/svg";
  const svg = document.createElementNS(ns, "svg");
  svg.setAttribute("class", "icon");
  svg.setAttribute("aria-hidden", "true");
  const use = document.createElementNS(ns, "use");
  use.setAttribute("href", "#i-" + name);
  svg.append(use);
  return svg;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const numbers = (digits) => new Intl.NumberFormat("de-DE", { maximumFractionDigits: digits });

function bytes(n) {
  const units = ["Byte", "KB", "MB", "GB", "TB"];
  let i = 0;
  while (n >= 1024 && i < units.length - 1) { n /= 1024; i++; }
  return numbers(i === 0 || n >= 100 ? 0 : 1).format(n) + " " + units[i];
}

function duration(sec) {
  if (!isFinite(sec) || sec < 1) return "gleich fertig";
  if (sec < 60) return "noch " + Math.round(sec) + " s";
  if (sec < 3600) return "noch " + Math.round(sec / 60) + " min";
  return "noch " + Math.floor(sec / 3600) + " h " + Math.round((sec % 3600) / 60) + " min";
}

const dateFormat = new Intl.DateTimeFormat("de-DE", { dateStyle: "medium", timeStyle: "short" });
const byName = new Intl.Collator("de", { numeric: true, sensitivity: "base" });
const join = (...parts) => parts.filter(Boolean).join("/");

/* ---------- Server ---------- */

class ApiError extends Error {
  constructor(status, body) {
    super(body.message || "Der Server antwortet nicht.");
    this.status = status;
    this.code = body.error || "network";
    this.body = body;
  }
}

async function call(method, path, params) {
  const pairs = new URLSearchParams();
  for (const [k, v] of Object.entries(params || {}))
    for (const one of Array.isArray(v) ? v : [v]) pairs.append(k, one);
  const options = { method, headers: { "X-Quickhost": "1" }, credentials: "same-origin" };
  let url = "/api/" + path;
  if (method === "GET") { if (params) url += "?" + pairs; } else options.body = pairs;
  let response, body = {};
  try {
    response = await fetch(url, options);
  } catch {
    throw new ApiError(0, {});
  }
  const text = await response.text().catch(() => "");
  try { body = JSON.parse(text); } catch { if (response.ok) throw new ApiError(0, {}); }
  if (response.ok) return body;
  if (response.status === 401) showLogin("Bitte noch einmal anmelden.");
  throw new ApiError(response.status, body);
}

/* ---------- Kleine Dialoge ---------- */

let toastTimer;
function toast(text) {
  $("toast").textContent = text;
  $("toast").classList.add("show");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => $("toast").classList.remove("show"), 5000);
}

let dialogQueue = Promise.resolve();

// buttons: [{value, label, kind}]. Ergebnis: {value, input, all}
function ask(options) {
  const run = () => new Promise((resolve) => {
    const dialog = $("dialog"), input = $("dialog-input");
    $("dialog-title").textContent = options.title;
    $("dialog-text").textContent = options.text || "";
    $("dialog-text").hidden = !options.text;
    input.hidden = options.input === undefined;
    input.required = options.input !== undefined;
    input.value = options.input || "";
    $("dialog-all").checked = false;
    $("dialog-all-label").hidden = !options.all;
    const cancel = el("button", { type: "button", onclick: () => dialog.close("") }, options.cancel || "Abbrechen");
    $("dialog-buttons").replaceChildren(cancel, ...options.buttons.map((b) =>
      el("button", { type: "submit", value: b.value, class: b.kind }, b.label)));
    dialog.returnValue = "";
    dialog.addEventListener("close", () =>
      resolve({ value: dialog.returnValue, input: input.value.trim(), all: $("dialog-all").checked }), { once: true });
    dialog.showModal();
    if (options.input !== undefined) {
      input.focus();
      const dot = options.input.lastIndexOf(".");
      input.setSelectionRange(0, options.selectStem && dot > 0 ? dot : options.input.length);
    }
  });
  dialogQueue = dialogQueue.then(run);
  return dialogQueue;
}

/* ---------- Anmeldung ---------- */

function showLogin(message) {
  $("app").hidden = true;
  $("login").hidden = false;
  $("transfers").hidden = true;  // Ohne Anmeldung sind keine Dateinamen zu sehen.
  $("login-error").textContent = message || "";
  if (document.activeElement !== $("password")) $("password").focus();
}

function showApp() {
  $("login").hidden = true;
  $("app").hidden = false;
  $("password").value = "";
  renderTransfers();
  refreshDrives();
  schedule();
}

$("login-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("login-error").textContent = "";
  const button = e.submitter || $("login-form").querySelector("button");
  button.disabled = true;
  try {
    await call("POST", "login", { password: $("password").value });
    showApp();
  } catch (err) {
    $("login-error").textContent = err.message;
    $("password").select();
  } finally {
    button.disabled = false;
  }
});

$("logout").addEventListener("click", async () => {
  if (unfinished() && !(await ask({
    title: "Trotzdem abmelden?", text: "Es laufen noch Uploads. Sie halten dann an.",
    buttons: [{ value: "yes", label: "Abmelden", kind: "danger" }],
  })).value) return;
  try { await call("POST", "logout"); } catch { return toast("Abmelden hat nicht geklappt. Bitte noch einmal versuchen."); }
  location.reload();
});

/* ---------- Laufwerke ---------- */

let drives = [];
let drivesShown = "";
const seenDrives = new Map();  // Kennung und Name
const here = { drive: "", path: "" };
const currentDrive = () => drives.find((d) => d.id === here.drive && d.state === "ok");

async function refreshDrives() {
  let data;
  try {
    data = await call("GET", "drives");
    $("offline").hidden = true;
  } catch (err) {
    if (err.status !== 401) $("offline").hidden = false;
    return;
  }
  const before = new Set(drives.filter((d) => d.state === "ok").map((d) => d.id));
  drives = data.drives;
  $("problem").hidden = !data.problem;
  $("problem").textContent = data.problem;
  const usable = drives.filter((d) => d.state === "ok");
  const added = usable.filter((d) => !before.has(d.id));
  // Ein Laufwerk ist (wieder) da: wartende Uploads sofort fortsetzen.
  if (added.length) wakeUploads();

  const shown = JSON.stringify([drives, here.drive]);
  if (shown !== drivesShown) { drivesShown = shown; renderDrives(); }
  $("no-drives").hidden = drives.length > 0;
  usable.forEach((d) => seenDrives.set(d.id, d.label || d.model));
  const present = Boolean(currentDrive());
  // Ist gerade keines offen, zeigt ein neu eingestecktes Laufwerk sofort seine Dateien.
  // Ein abgezogenes bleibt gemerkt und geht nach dem Einstecken im selben Ordner weiter.
  const open = present ? null : seenDrives.has(here.drive) ? added[0] : usable[0];
  if (open) return go(open.id, "", true);
  $("removed").hidden = present || !usable.length;
  if ($("removed").dataset.drive !== here.drive) {
    const name = seenDrives.get(here.drive);
    $("removed").dataset.drive = here.drive;
    $("removed").textContent = `„${name}“ ist entfernt. Wähle oben ein anderes Laufwerk. Sobald „${name}“ wieder eingesteckt ist, erscheinen die Dateien hier von selbst.`;
  }
  if (present && ($("browser").hidden || !before.has(here.drive))) loadFolder();
  if (!present) $("browser").hidden = true;
}

function renderDrives() {
  $("drives").replaceChildren(...drives.map((d) => {
    const ok = d.state === "ok";
    const used = d.total ? (d.total - d.free) / d.total : 0;
    const bar = el("i");
    bar.style.width = (used * 100).toFixed(1) + "%";
    const facts = [d.kind, d.fs, d.speed].filter(Boolean).join(" · ");
    return el("article", { class: "drive" + (ok ? "" : " off") + (ok && d.id === here.drive ? " current" : "") },
      el("div", { class: "drive-head" },
        icon(d.kind === "USB-Stick" ? "stick" : d.kind === "Speicherkarte" ? "card" : "disk"),
        el("div", { class: "drive-name" },
          el("button", { class: "drive-open", disabled: !ok, onclick: () => go(d.id, "") }, d.label || d.model),
          el("small", {}, facts),
          d.model && d.model !== d.label ? el("small", {}, d.model) : null)),
      ok ? el("div", { class: "meter" + (used > 0.95 ? " low" : ""), role: "img", "aria-label": `${Math.round(used * 100)} % belegt` }, bar) : null,
      ok ? el("div", { class: "space" }, el("strong", {}, bytes(d.free) + " frei"), el("span", {}, "von " + bytes(d.total)))
         : el("div", { class: "space" }, el("span", {}, bytes(d.total))),
      d.note ? el("p", { class: "note" }, d.note) : null,
      ok ? el("button", { "aria-label": `${d.label} sicher entfernen`, onclick: () => eject(d) }, icon("eject"), "Sicher entfernen") : null,
      d.state === "ejected" ? el("button", { onclick: () => remount(d) }, "Wieder benutzen") : null);
  }));
}

async function eject(d, force) {
  const waiting = uploads.filter((u) => u.drive === d.id && u.state !== "done" && u.state !== "error").length;
  if (!force && (waiting || d.transfers)) {
    const answer = await ask({
      title: `„${d.label}“ entfernen?`,
      text: "Auf dieses Laufwerk wird gerade zugegriffen. Laufende Übertragungen halten an. Uploads gehen weiter, sobald es wieder eingesteckt ist.",
      buttons: [{ value: "yes", label: "Trotzdem entfernen", kind: "danger" }],
    });
    if (!answer.value) return;
    force = true;
  }
  toast(`„${d.label}“ wird sicher entfernt …`);
  try {
    await call("POST", "eject", { drive: d.id, force: force ? 1 : 0 });
    toast(`„${d.label}“ kann jetzt abgezogen werden.`);
  } catch (err) {
    toast(err.message);
  }
  refreshDrives();
}

async function remount(d) {
  try { await call("POST", "mount", { drive: d.id }); } catch (err) { toast(err.message); }
  setTimeout(refreshDrives, 1500);
}

/* ---------- Ordner ---------- */

let entries = [];
let marked = new Set();
let shownRows = 0;
let sort = { key: "n", up: true };
let listing = 0;

const extension = (name) => {
  const dot = name.lastIndexOf(".");
  return dot > 0 && name.length - dot <= 11 ? name.slice(dot + 1).toUpperCase() : "";
};

const groups = {
  Bild: "JPG JPEG PNG GIF WEBP HEIC AVIF BMP TIF TIFF SVG RAW CR2 NEF DNG PSD",
  Video: "MP4 MKV MOV AVI WEBM WMV M4V MPG MPEG TS",
  Musik: "MP3 FLAC WAV OGG M4A AAC OPUS WMA",
  Dokument: "PDF DOC DOCX ODT RTF TXT MD EPUB PAGES",
  Tabelle: "XLS XLSX ODS CSV NUMBERS",
  Präsentation: "PPT PPTX ODP KEY",
  Archiv: "ZIP RAR 7Z TAR GZ BZ2 XZ ZST",
  Programm: "EXE MSI APK DEB RPM DMG JAR APPIMAGE",
  Abbild: "ISO IMG VHD VHDX VMDK QCOW2",
  CAD: "DWG DXF STEP STP STL IGES IGS 3MF SLDPRT SLDASM IPT IAM F3D FCSTD OBJ",
  Code: "C CPP H HPP PY JS HTML CSS JSON XML YML YAML SH PS1 JAVA GCODE NC",
};
const groupOf = new Map(Object.entries(groups).flatMap(([g, list]) => list.split(" ").map((x) => [x, g])));

function typeText(e) {
  if (e.d) return "Ordner";
  if (!e.x) return "Datei";
  const group = groupOf.get(e.x);
  return group ? `${e.x} (${group})` : e.x;
}

function go(drive, path, replace) {
  const hash = "#/" + [drive, ...path.split("/").filter(Boolean)].map(encodeURIComponent).join("/");
  if (hash === location.hash) return readHash();
  if (replace) { history.replaceState(null, "", hash); readHash(); } else location.hash = hash;
}

function readHash() {
  let parts = [];
  try { parts = location.hash.replace(/^#\/?/, "").split("/").filter(Boolean).map(decodeURIComponent); } catch { /* ungueltig */ }
  here.drive = parts.shift() || "";
  here.path = parts.join("/");
  marked.clear();
  drivesShown = "";
  renderDrives();
  loadFolder();
}
window.addEventListener("hashchange", readHash);

async function loadFolder(quiet) {
  const drive = currentDrive(), ticket = ++listing, { path } = here;
  $("browser").hidden = !drive;
  if (!drive) return;
  $("removed").hidden = true;
  if (!quiet) renderCrumbs(drive);
  $("actions").hidden = drive.readOnly;
  let list;
  try {
    list = await call("GET", "list", { drive: drive.id, path });
  } catch (err) {
    if (ticket !== listing || quiet) return;
    if (err.code === "not_found" && path) {
      toast("Diesen Ordner gibt es nicht mehr.");
      return go(drive.id, "", true);
    }
    entries = [];
    renderRows();
    $("folder-empty").hidden = false;
    $("folder-empty").textContent = err.message;
    return;
  }
  if (ticket !== listing) return;
  for (const e of list) e.x = e.d ? "" : extension(e.n);
  const same = quiet && JSON.stringify(list) === JSON.stringify(entries.slice().sort((a, b) => a.i - b.i).map(({ i, ...e }) => e));
  if (!same) {
    list.forEach((e, i) => { e.i = i; });
    entries = list;
    const names = new Set(list.map((e) => e.n));
    marked = new Set([...marked].filter((n) => names.has(n)));
    sortEntries();
    renderRows(quiet ? shownRows : 0);
  }
  loadPartials(drive, ticket);
}

function renderCrumbs(drive) {
  const parts = here.path.split("/").filter(Boolean), nodes = [];
  [drive.label, ...parts].forEach((name, i) => {
    if (i) nodes.push(el("span", { "aria-hidden": "true" }, "/"));
    nodes.push(el("button", { onclick: () => go(drive.id, parts.slice(0, i).join("/")) }, name));
  });
  $("crumbs").replaceChildren(...nodes);
}

function sortEntries() {
  const { key, up } = sort, dir = up ? 1 : -1;
  entries.sort((a, b) => b.d - a.d ||
    dir * (key === "n" ? 0 : key === "x" ? byName.compare(a.x, b.x) : a.d ? 0 : a[key] - b[key]) ||
    (key === "n" ? dir : 1) * byName.compare(a.n, b.n));
  document.querySelectorAll("th button").forEach((b) => {
    if (b.dataset.sort === key) b.parentNode.setAttribute("aria-sort", up ? "ascending" : "descending");
    else b.parentNode.removeAttribute("aria-sort");
  });
}
document.querySelectorAll("th button").forEach((b) => b.addEventListener("click", () => {
  const key = b.dataset.sort;
  sort = { key, up: sort.key === key ? !sort.up : key === "n" || key === "x" };
  sortEntries();
  renderRows();
}));

const kRows = 300;

function renderRows(atLeast) {
  $("rows").replaceChildren();
  shownRows = 0;
  $("files").hidden = !entries.length;
  $("folder-empty").hidden = entries.length > 0;
  $("folder-empty").textContent = currentDrive()?.readOnly ? "Dieser Ordner ist leer."
    : "Dieser Ordner ist leer. Ziehe Dateien hierher, um sie hochzuladen.";
  do moreRows(); while (shownRows < Math.min(atLeast || 0, entries.length));
  renderSelection();
}

function moreRows() {
  const next = entries.slice(shownRows, shownRows + kRows);
  shownRows += next.length;
  $("rows").append(...next.map(row));
}
new IntersectionObserver((seen) => {
  if (seen[0].isIntersecting && shownRows < entries.length) moreRows();
}, { rootMargin: "600px" }).observe($("more"));

function row(e) {
  const drive = currentDrive(), path = join(here.path, e.n), when = e.t > 0 ? dateFormat.format(e.t * 1000) : "";
  const url = "/api/download?" + new URLSearchParams({ drive: here.drive, path });
  const label = el("b", {}, e.n, el("small", {}, e.d ? "Ordner" : [bytes(e.s), when].filter(Boolean).join(" · ")));
  const box = el("input", { type: "checkbox", "aria-label": `${e.n} auswählen` });
  box.checked = marked.has(e.n);
  const tr = el("tr", { class: box.checked ? "marked" : undefined },
    el("td", { class: "c-check" }, box),
    el("td", { class: "c-name" }, e.d
      ? el("button", { class: "entry", onclick: () => go(here.drive, path) }, el("span", { class: "tile" }, icon("folder")), label)
      : el("a", { class: "entry", href: url, download: e.n }, el("span", { class: "tile", "aria-hidden": "true" }, e.x.slice(0, 4) || "?"), label)),
    el("td", { class: "c-type" }, typeText(e)),
    el("td", { class: "c-size" }, e.d ? "" : bytes(e.s)),
    el("td", { class: "c-date" }, when),
    el("td", { class: "c-act" },
      e.d ? el("button", { title: "Als ZIP herunterladen", "aria-label": `${e.n} als ZIP herunterladen`, onclick: () => zip([e.n]) }, icon("down"))
          : el("a", { href: url, download: e.n, title: "Herunterladen", "aria-label": `${e.n} herunterladen` }, icon("down")),
      drive?.readOnly ? null : el("button", { title: "Umbenennen", "aria-label": `${e.n} umbenennen`, onclick: () => rename(e) }, icon("pen")),
      drive?.readOnly ? null : el("button", { title: "Löschen", "aria-label": `${e.n} löschen`, onclick: () => remove([e]) }, icon("bin"))));
  box.addEventListener("change", () => {
    if (box.checked) marked.add(e.n); else marked.delete(e.n);
    tr.classList.toggle("marked", box.checked);
    renderSelection();
  });
  return tr;
}

function renderSelection() {
  const list = entries.filter((e) => marked.has(e.n)), size = list.reduce((sum, e) => sum + (e.d ? 0 : e.s), 0);
  $("selection").hidden = !list.length;
  $("selection-text").textContent = `${list.length} ausgewählt` + (size ? `, ${bytes(size)}` : "");
  $("sel-delete").hidden = Boolean(currentDrive()?.readOnly);
  $("check-all").checked = entries.length > 0 && list.length === entries.length;
  $("check-all").indeterminate = list.length > 0 && list.length < entries.length;
}
$("check-all").addEventListener("change", (e) => {
  marked = new Set(e.target.checked ? entries.map((x) => x.n) : []);
  renderRows(shownRows);
});
$("sel-none").addEventListener("click", () => { marked.clear(); renderRows(shownRows); });
$("sel-zip").addEventListener("click", () => zip([...marked]));
$("sel-delete").addEventListener("click", () => remove(entries.filter((e) => marked.has(e.n))));

function zip(names) {
  const form = el("form", { method: "post", action: "/api/zip", target: "download-frame", hidden: true });
  const field = (name, value) => {
    const input = el("input", { type: "hidden", name });
    input.value = value;
    form.append(input);
  };
  field("drive", here.drive);
  field("path", here.path);
  names.forEach((n) => field("name", n));
  document.body.append(form);
  form.submit();
  form.remove();
  toast("Die ZIP-Datei wird beim Herunterladen gepackt.");
}

$("new-folder").addEventListener("click", async () => {
  const answer = await ask({ title: "Neuer Ordner", input: "", buttons: [{ value: "ok", label: "Anlegen", kind: "primary" }] });
  if (!answer.value || !answer.input) return;
  try { await call("POST", "mkdir", { drive: here.drive, path: here.path, name: answer.input }); } catch (err) { toast(err.message); }
  loadFolder(true);
});

async function rename(e) {
  const answer = await ask({ title: "Umbenennen", input: e.n, selectStem: !e.d, buttons: [{ value: "ok", label: "Umbenennen", kind: "primary" }] });
  if (!answer.value || !answer.input || answer.input === e.n) return;
  try { await call("POST", "rename", { drive: here.drive, path: here.path, name: e.n, to: answer.input }); } catch (err) { toast(err.message); }
  loadFolder(true);
}

async function remove(list) {
  if (!list.length) return;
  const folders = list.some((e) => e.d);
  const answer = await ask({
    title: list.length === 1 ? `„${list[0].n}“ löschen?` : `${list.length} Einträge löschen?`,
    text: (folders ? "Ordner werden mit ihrem ganzen Inhalt gelöscht. " : "") + "Das lässt sich nicht rückgängig machen.",
    buttons: [{ value: "yes", label: "Endgültig löschen", kind: "danger" }],
  });
  if (!answer.value) return;
  try {
    await call("POST", "delete", { drive: here.drive, path: here.path, name: list.map((e) => e.n) });
    toast(list.length === 1 ? "Gelöscht." : `${list.length} Einträge gelöscht.`);
  } catch (err) {
    toast(err.message);
  }
  loadFolder(true);
  refreshDrives();
}

// Uploads, die frueher abgebrochen wurden und noch auf dem Laufwerk liegen.
async function loadPartials(drive, ticket) {
  if (drive.readOnly) return $("partials").replaceChildren();
  let list = [];
  try { list = await call("GET", "uploads", { drive: drive.id }); } catch { return; }
  if (ticket !== listing) return;
  const mine = new Set(uploads.map((u) => u.id));
  $("partials").replaceChildren(...list.filter((p) => !p.active && !mine.has(p.id)).map((p) =>
    el("div", { class: "partial" },
      el("span", {}, el("strong", {}, join(p.dir, p.name)), ` ist erst zu ${p.size ? Math.floor(p.done / p.size * 100) : 0} % hochgeladen. Zum Fortsetzen dieselbe Datei noch einmal in denselben Ordner hochladen.`),
      el("button", { onclick: async () => {
        try { await call("POST", "upload/abort", { drive: drive.id, id: p.id }); } catch (err) { toast(err.message); }
        loadFolder(true);
        refreshDrives();
      } }, "Verwerfen"))));
}

/* ---------- Uploads ---------- */

const uploads = [];
let uploading = null;
let wakeTimer;
const client = sessionStorage.client || (sessionStorage.client = Math.random().toString(36).slice(2));
const unfinished = () => uploads.some((u) => ["wait", "run", "ask"].includes(u.state));

// files: [{file, dir}], dir ist relativ zum aktuellen Ordner
function addUploads(files) {
  const drive = currentDrive();
  if (!drive || !files.length) return;
  if (drive.readOnly) return toast("Dieses Laufwerk ist nur lesbar.");
  const batch = { conflict: "", skip: false };
  for (const { file, dir } of files) {
    uploads.push({
      file, batch, drive: drive.id, driveLabel: drive.label, dir: join(here.path, dir), create: Boolean(dir),
      state: "wait", text: "Wartet", sent: 0, id: "", conflict: "", notBefore: 0, tries: 0, speed: 0,
    });
  }
  renderTransfers();
  schedule();
}

function schedule() {
  clearTimeout(wakeTimer);
  if (uploading || $("app").hidden) return;
  const waiting = uploads.filter((u) => u.state === "wait"), now = Date.now();
  const next = waiting.find((u) => u.notBefore <= now);
  if (next) {
    uploading = next;
    keepAwake(true);
    runUpload(next).finally(() => { uploading = null; renderTransfers(); schedule(); });
  } else if (waiting.length) {
    wakeTimer = setTimeout(schedule, Math.max(50, Math.min(...waiting.map((u) => u.notBefore)) - now));
  } else {
    keepAwake(false);
  }
}

function wakeUploads() {
  uploads.forEach((u) => { if (u.state === "wait") u.notBefore = 0; });
  schedule();
}
window.addEventListener("online", wakeUploads);

async function runUpload(u) {
  u.state = "run";
  u.text = "Startet …";
  u.speed = 0;
  renderTransfers();
  try {
    let offset, piece;
    ({ id: u.id, offset, piece } = await startUpload(u));
    u.sent = offset;
    while (offset < u.file.size) {
      if (u.state !== "run") return;
      offset = (await sendPiece(u, offset, Math.min(piece, u.file.size - offset))).offset;
      u.sent = offset;
      u.tries = 0;
    }
    if (u.state !== "run") return;
    u.text = "Wird abgeschlossen …";
    renderTransfer(u);
    await call("POST", "upload/finish", { id: u.id });
    u.state = "done";
    u.text = "Fertig";
    if (u.drive === here.drive && (u.dir === here.path || u.dir.startsWith(here.path ? here.path + "/" : ""))) loadSoon();
  } catch (err) {
    await uploadFailed(u, err);
  }
}

const startUpload = (u) => call("POST", "upload/start", {
  drive: u.drive, dir: u.dir, create: u.create ? 1 : 0, name: u.file.name, size: u.file.size,
  mtime: Math.floor(u.file.lastModified / 1000), conflict: u.conflict || u.batch.conflict, client,
});

// Fragt nach, waehrend die uebrigen Uploads weiterlaufen.
let questions = Promise.resolve();
function askConflict(u, old) {
  u.state = "ask";
  u.text = "Gibt es schon, wartet auf deine Antwort";
  questions = questions.then(async () => {
    const { batch } = u;
    if (u.state !== "ask") return;
    if (!batch.conflict && !batch.skip) {
      const answer = await ask({
        title: `„${u.file.name}“ gibt es schon`,
        text: `Vorhanden: ${bytes(old.size)}, ${dateFormat.format(old.mtime * 1000)}\nNeu: ${bytes(u.file.size)}, ${dateFormat.format(u.file.lastModified)}`,
        all: uploads.some((o) => o !== u && o.batch === batch && ["wait", "ask"].includes(o.state)),
        cancel: "Überspringen",
        buttons: [{ value: "keep", label: "Beide behalten" }, { value: "replace", label: "Ersetzen", kind: "primary" }],
      });
      if (answer.all) {
        batch.conflict = answer.value;
        batch.skip = !answer.value;
      }
      u.conflict = answer.value;
    }
    if (u.state !== "ask") return;
    if (u.conflict || batch.conflict) return resume(u);
    skip(u);
    renderTransfers();
  });
}

function skip(u) {
  u.state = "done";
  u.text = "Übersprungen, gibt es schon";
}

// XMLHttpRequest, weil fetch keinen Fortschritt beim Senden meldet.
function sendPiece(u, offset, length) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    let last = performance.now(), lastSent = 0, watchdog, limit = 60000;
    const alive = () => { clearTimeout(watchdog); watchdog = setTimeout(() => xhr.abort(), limit); };
    xhr.open("PUT", "/api/upload?" + new URLSearchParams({ id: u.id, offset }));
    xhr.setRequestHeader("X-Quickhost", "1");
    xhr.setRequestHeader("Content-Type", "application/octet-stream");
    xhr.upload.onprogress = (e) => {
      const now = performance.now(), sec = (now - last) / 1000;
      if (e.loaded >= length) limit = 300000; // Ein langsamer Stick braucht Zeit zum Schreiben.
      alive();
      if (sec < 0.4 && e.loaded < length) return;
      const speed = (e.loaded - lastSent) / Math.max(sec, 0.05);
      u.speed = u.speed ? u.speed * 0.8 + speed * 0.2 : speed;
      last = now;
      lastSent = e.loaded;
      u.sent = offset + e.loaded;
      u.text = `${bytes(u.speed)}/s, ${duration((u.file.size - u.sent) / u.speed)}`;
      renderTransfer(u);
    };
    xhr.onloadend = () => {
      clearTimeout(watchdog);
      u.xhr = null;
      let body = {};
      try { body = JSON.parse(xhr.responseText); } catch { /* z. B. Fehlerseite von Caddy */ }
      if (xhr.status === 200 && "offset" in body) resolve(body);
      else if (body.error === "offset") resolve(body); // Der Server kennt die richtige Stelle.
      else reject(new ApiError(xhr.status, body));
    };
    u.xhr = xhr;
    alive();
    xhr.send(u.file.slice(offset, offset + length));
  });
}

const fatal = new Set(["full", "too_big", "bad_name", "read_only", "no_dir", "is_dir", "bad_request", "forbidden"]);

async function uploadFailed(u, err) {
  if (u.state !== "run") return; // Angehalten oder abgebrochen
  if (err.status === 401) {
    showLogin("Bitte noch einmal anmelden. Der Upload geht danach weiter.");
    u.state = "wait";
    u.text = "Wartet auf Anmeldung";
    return;
  }
  if (!fatal.has(err.code) && err.status === 0) {
    // Netz weg oder Datei auf dem eigenen Geraet nicht mehr lesbar?
    try {
      await u.file.slice(0, 1).arrayBuffer();
    } catch {
      err = new ApiError(1, { error: "forbidden", message: "Die Datei wurde auf deinem Gerät verändert oder verschoben." });
    }
  }
  if (err.code === "exists") return u.batch.skip ? skip(u) : askConflict(u, err.body);
  if (fatal.has(err.code)) {
    u.state = "error";
    u.text = err.message;
    return;
  }
  u.tries++;
  u.state = "wait";
  const wait = err.code === "drive" || err.code === "busy" ? 3 : Math.min(15, 2 ** Math.min(u.tries - 1, 4));
  u.notBefore = Date.now() + (err.code === "restart" ? 200 : wait * 1000);
  u.text = err.code === "drive" ? `Wartet auf „${u.driveLabel}“`
    : err.code === "busy" ? "Wird schon hochgeladen, wartet" : "Verbindung unterbrochen, geht gleich weiter";
}

function pause(u) {
  u.state = "paused";
  u.text = "Angehalten";
  if (u.xhr) u.xhr.abort();
  renderTransfers();
}

function resume(u) {
  u.state = "wait";
  u.text = "Wartet";
  u.notBefore = 0;
  u.tries = 0;
  renderTransfers();
  schedule();
}

async function cancel(u) {
  const done = u.state === "done";
  u.state = "gone";
  if (u.xhr) u.xhr.abort();
  uploads.splice(uploads.indexOf(u), 1);
  renderTransfers();
  if (done || !u.id) return;
  for (let i = 0; i < 3; i++) {
    try { await call("POST", "upload/abort", { drive: u.drive, id: u.id }); break; } catch { await sleep(1500); }
  }
  refreshDrives();
}

function renderTransfers() {
  $("transfers").hidden = !uploads.length || $("app").hidden;
  const open = uploads.filter((u) => u.state !== "done").length;
  $("transfers-title").textContent = open ? `${open} ${open === 1 ? "Upload" : "Uploads"} offen` : "Uploads fertig";
  $("transfers-clear").hidden = !uploads.some((u) => u.state === "done");
  // Bei Tausenden Dateien nur die wichtigsten zeigen.
  const rank = { run: 0, ask: 1, error: 1, paused: 2, wait: 3, done: 4 };
  const list = uploads.slice().sort((a, b) => rank[a.state] - rank[b.state]);
  $("transfer-list").replaceChildren(...list.slice(0, 50).map((u) => {
    const tool = (name, text, action) => el("button", { class: "square quiet", title: text, "aria-label": `${u.file.name}: ${text}`, onclick: () => action(u) }, icon(name));
    u.bar = el("i");
    u.info = el("small");
    const li = el("li", { class: u.state },
      el("div", {}, el("b", { title: join(u.dir, u.file.name) }, u.file.name), u.info),
      el("div", { class: "tools" },
        u.state === "run" || u.state === "wait" ? tool("pause", "Anhalten", pause) : null,
        u.state === "paused" ? tool("play", "Fortsetzen", resume) : null,
        u.state === "error" ? tool("retry", "Noch einmal versuchen", resume) : null,
        tool("close", u.state === "done" ? "Ausblenden" : "Abbrechen", cancel)),
      u.state === "done" ? null : el("div", { class: "meter" }, u.bar));
    renderTransfer(u);
    return li;
  }), ...(list.length > 50 ? [el("li", {}, el("small", {}, `und ${list.length - 50} weitere`))] : []));
}

function renderTransfer(u) {
  if (!u.info) return;
  const part = u.file.size ? u.sent / u.file.size : 0;
  u.bar.style.width = (part * 100).toFixed(2) + "%";
  u.info.textContent = u.state === "done" ? `${bytes(u.file.size)}. ${u.text}`
    : `${Math.floor(part * 100)} % von ${bytes(u.file.size)}. ${u.text}`;
}

$("transfers-clear").addEventListener("click", () => {
  for (let i = uploads.length - 1; i >= 0; i--) if (uploads[i].state === "done") uploads.splice(i, 1);
  renderTransfers();
});

let soon;
function loadSoon() {
  if (soon) return;
  soon = setTimeout(() => { soon = null; loadFolder(true); refreshDrives(); }, 700);
}

// Das Geraet soll waehrend eines Uploads nicht einschlafen.
let wakeLock = null;
async function keepAwake(on) {
  try {
    if (on && !wakeLock && navigator.wakeLock && !document.hidden) {
      wakeLock = await navigator.wakeLock.request("screen");
      wakeLock.addEventListener("release", () => { wakeLock = null; });
    } else if (!on && wakeLock) {
      await wakeLock.release();
    }
  } catch { /* nicht unterstuetzt */ }
}

window.addEventListener("beforeunload", (e) => { if (unfinished()) e.preventDefault(); });

/* ---------- Dateien auswaehlen und hineinziehen ---------- */

$("up-files").addEventListener("click", () => $("pick-files").click());
$("up-folder").addEventListener("click", () => $("pick-folder").click());
for (const id of ["pick-files", "pick-folder"]) {
  $(id).addEventListener("change", (e) => {
    addUploads([...e.target.files].map((file) => ({ file, dir: (file.webkitRelativePath || "").split("/").slice(0, -1).join("/") })));
    e.target.value = "";
  });
}

async function readTree(entry, dir, out) {
  if (entry.isFile) {
    out.push({ file: await new Promise((ok, no) => entry.file(ok, no)), dir });
  } else if (entry.isDirectory) {
    const reader = entry.createReader(), inner = join(dir, entry.name);
    for (;;) {
      const some = await new Promise((ok, no) => reader.readEntries(ok, no));
      if (!some.length) break;
      for (const child of some) await readTree(child, inner, out);
    }
  }
}

let dragDepth = 0;
const dragsFiles = (e) => !$("app").hidden && e.dataTransfer && [...e.dataTransfer.types].includes("Files");
window.addEventListener("dragenter", (e) => {
  if (!dragsFiles(e)) return;
  e.preventDefault();
  dragDepth++;
  const drive = currentDrive();
  $("drop-target").textContent = drive ? "nach " + [drive.label, here.path].filter(Boolean).join("/") : "Zuerst ein Laufwerk einstecken";
  $("drop").hidden = false;
});
window.addEventListener("dragover", (e) => { if (dragsFiles(e)) e.preventDefault(); });
window.addEventListener("dragleave", (e) => {
  if (dragsFiles(e) && --dragDepth <= 0) { dragDepth = 0; $("drop").hidden = true; }
});
window.addEventListener("drop", async (e) => {
  if (!dragsFiles(e)) return;
  e.preventDefault();
  dragDepth = 0;
  $("drop").hidden = true;
  if (!currentDrive()) return toast("Zuerst ein Laufwerk einstecken.");
  // Die Eintraege sind nur waehrend dieses Ereignisses lesbar.
  const items = [...e.dataTransfer.items].filter((i) => i.kind === "file").map((i) => i.webkitGetAsEntry?.() || i.getAsFile());
  const target = { ...here }, out = [];
  try {
    for (const item of items) {
      if (item instanceof File) out.push({ file: item, dir: "" });
      else if (item) await readTree(item, "", out);
    }
  } catch {
    toast("Einige Dateien ließen sich nicht lesen.");
  }
  if (target.drive !== here.drive || target.path !== here.path) return toast("Bitte im Zielordner bleiben, bis alle Dateien eingelesen sind.");
  addUploads(out);
});

/* ---------- Start ---------- */

setInterval(() => { if (!document.hidden && !$("app").hidden) refreshDrives(); }, 3000);
setInterval(() => {
  if (!document.hidden && !$("app").hidden && !marked.size && entries.length < 2000 && !$("dialog").open) loadFolder(true);
}, 15000);
document.addEventListener("visibilitychange", () => {
  if (document.hidden || $("app").hidden) return;
  refreshDrives();
  if (uploading) keepAwake(true);
});

(async () => {
  for (;;) {
    try {
      const state = await call("GET", "state");
      $("offline").hidden = true;
      readHash();
      if (state.loggedIn) showApp();
      else showLogin();
      if (!state.configured)
        $("login-hint").textContent = "Es ist noch kein Passwort gesetzt. Trage es in der docker-compose.yml bei PASSWORD ein und starte den Container neu.";
      return;
    } catch {
      showLogin("Der Server ist nicht erreichbar. Neuer Versuch läuft …");
      await sleep(3000);
    }
  }
})();
