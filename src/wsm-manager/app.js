"use strict";
// WSM library. Talks to wsmd on 127.0.0.1:17421. Never shows virtualization vocabulary to the user.
const API = location.origin.startsWith("http") ? location.origin : "http://127.0.0.1:17421";
const $ = (id) => document.getElementById(id);
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;
const SYSTEM_APPS = [
  { id: "com.apple.finder", name: "Finder", path: "/System/Library/CoreServices/Finder.app" },
  { id: "com.apple.systempreferences", name: "System Settings", path: "/System/Applications/System Settings.app" },
  { id: "com.apple.Console", name: "Console", path: "/System/Applications/Utilities/Console.app" },
  { id: "com.apple.DiskUtility", name: "Disk Utility", path: "/System/Applications/Utilities/Disk Utility.app" },
  { id: "com.apple.MobileSMS", name: "Messages", path: "/System/Applications/Messages.app" },
  { id: "com.apple.FaceTime", name: "FaceTime", path: "/System/Applications/FaceTime.app" },
  { id: "com.apple.Terminal", name: "Terminal", path: "/System/Applications/Utilities/Terminal.app" },
  { id: "com.apple.ActivityMonitor", name: "Activity Monitor", path: "/System/Applications/Utilities/Activity Monitor.app" },
  { id: "com.apple.calculator", name: "Calculator", path: "/System/Applications/Calculator.app" },
  { id: "com.apple.iCal", name: "Calendar", path: "/System/Applications/Calendar.app" },
  { id: "com.apple.Notes", name: "Notes", path: "/System/Applications/Notes.app" },
  { id: "com.apple.reminders", name: "Reminders", path: "/System/Applications/Reminders.app" },
  { id: "com.apple.Preview", name: "Preview", path: "/System/Applications/Preview.app" },
  { id: "com.apple.Photos", name: "Photos", path: "/System/Applications/Photos.app" },
  { id: "com.apple.Music", name: "Music", path: "/System/Applications/Music.app" },
  { id: "com.apple.mail", name: "Mail", path: "/System/Applications/Mail.app" },
  { id: "com.apple.Maps", name: "Maps", path: "/System/Applications/Maps.app" },
  { id: "com.apple.weather", name: "Weather", path: "/System/Applications/Weather.app" },
  { id: "com.apple.clock", name: "Clock", path: "/System/Applications/Clock.app" },
  { id: "com.apple.AddressBook", name: "Contacts", path: "/System/Applications/Contacts.app" },
  { id: "com.apple.QuickTimePlayerX", name: "QuickTime Player", path: "/System/Applications/QuickTime Player.app" },
  { id: "com.apple.shortcuts", name: "Shortcuts", path: "/System/Applications/Shortcuts.app" },
  { id: "com.apple.freeform", name: "Freeform", path: "/System/Applications/Freeform.app" },
  { id: "com.apple.Stickies", name: "Stickies", path: "/System/Applications/Stickies.app" },
  { id: "com.apple.FontBook", name: "Font Book", path: "/System/Applications/Font Book.app" },
  { id: "com.apple.ScriptEditor2", name: "Script Editor", path: "/System/Applications/Utilities/Script Editor.app" },
  { id: "com.apple.SystemProfiler", name: "System Information", path: "/System/Applications/Utilities/System Information.app" },
  { id: "com.apple.screenshot.launcher", name: "Screenshot", path: "/System/Applications/Utilities/Screenshot.app" },
  { id: "com.apple.Automator", name: "Automator", path: "/System/Applications/Automator.app" },
  { id: "com.apple.podcasts", name: "Podcasts", path: "/System/Applications/Podcasts.app" },
  { id: "com.apple.TV", name: "TV", path: "/System/Applications/TV.app" },
  { id: "com.apple.iBooksX", name: "Books", path: "/System/Applications/Books.app" },
  { id: "com.apple.Passwords", name: "Passwords", path: "/System/Applications/Passwords.app" },
  { id: "com.apple.PhotoBooth", name: "Photo Booth", path: "/System/Applications/Photo Booth.app" },
  { id: "com.apple.VoiceMemos", name: "Voice Memos", path: "/System/Applications/VoiceMemos.app" },
  { id: "com.apple.stocks", name: "Stocks", path: "/System/Applications/Stocks.app" },
  { id: "com.apple.Chess", name: "Chess", path: "/System/Applications/Chess.app" },
  { id: "com.apple.Dictionary", name: "Dictionary", path: "/System/Applications/Dictionary.app" },
];
const SYSTEM_APP_IDS = new Set(SYSTEM_APPS.map((app) => app.id));
const ICON = (name) => `<svg class="i" aria-hidden="true"><use href="/ui/icons.svg#i-${name}"/></svg>`;

const state = {
  apps: [], runtime: "unknown", setup: null, vm: null, busy: new Set(), running: new Set(),
  menuFor: null, menuTrigger: null, install: null, lastJobSeen: 0, justInstalled: new Set(), unreachable: 0, host: null,
};

async function api(path, opts = {}) {
  const r = await fetch(API + path, opts);
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  if (!r.ok && body && body.ok === undefined) body.ok = false;
  return body;
}
const NO_SERVICE = "WSM's background service isn't responding. Close and reopen WSM.";

// ---------- runtime status ----------
// tone: ready | busy | idle | bad. "label" is the short form for the side panel.
const RUNTIME_COPY = {
  ready:             { tone: "ready", label: "Running",        text: "Ready" },
  waiting_for_guest: { tone: "busy",  label: "Starting",       text: "Starting. Apps can open once macOS is up." },
  setup_attention:   { tone: "bad",   label: "Needs attention", text: "macOS setup needs attention. Save a diagnostic report in Settings." },
  booting:           { tone: "busy",  label: "Starting",       text: "Starting. Apps can open once macOS is up." },
  starting:          { tone: "busy",  label: "Starting",       text: "Starting. Apps can open once macOS is up." },
  stopping:          { tone: "busy",  label: "Stopping",       text: "Stopping macOS." },
  paused:            { tone: "idle",  label: "Resting",        text: "Resting. Apps open in a few seconds." },
  stopped:           { tone: "idle",  label: "Shut down",      text: "Shut down. Opening an app starts it." },
  crashed:           { tone: "bad",   label: "Stopped",        text: "The runtime stopped unexpectedly.", action: ["Restart", () => restartRuntime()] },
  not_installed:     { tone: "bad",   label: "Not installed",  text: "The macOS runtime isn't installed yet.", action: ["Set up now", () => (location.href = "/setup")] },
  unreachable:       { tone: "bad",   label: "No connection",  text: "Can't reach WSM's background service." },
};
const AWAKE = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"];

const fmtUptime = (ms) => {
  const m = Math.floor(ms / 60000);
  if (m < 1) return "Under 1 min";
  if (m < 60) return `${m} min`;
  const h = Math.floor(m / 60);
  return h < 48 ? `${h} h ${String(m % 60).padStart(2, "0")} min` : `${Math.floor(h / 24)} days`;
};
const gbText = (mb) => `${(mb / 1024).toFixed(1).replace(/\.0$/, "")} GB`;

function renderStatus() {
  let s = RUNTIME_COPY[state.runtime] || { tone: "idle", label: "Checking", text: "Checking the runtime" };
  const label = s.label;
  if (state.setup && state.setup.running) {
    s = { tone: "busy", text: state.setup.state === "downloading" ? "Downloading macOS." : `Installing the runtime, ${Math.round(state.setup.percent || 0)}%.` };
  }
  if (state.runtime === "ready" && state.running.size) {
    const n = state.running.size;
    s = { tone: "ready", text: `Ready. ${n} ${n === 1 ? "app" : "apps"} open.` };
  }
  const status = $("status");
  status.dataset.tone = s.tone;
  if ($("status-text").textContent !== s.text) $("status-text").textContent = s.text;
  const a = $("status-action");
  if (s.action) { a.hidden = false; a.textContent = s.action[0]; a.onclick = s.action[1]; } else a.hidden = true;

  // Side panel
  const vm = state.vm, live = AWAKE.includes(state.runtime) || state.runtime === "paused";
  $("rt-dot").dataset.tone = s.tone;
  $("rt-label").textContent = label;
  $("rt-sub").textContent = state.runtime === "paused" ? "Held in memory" : state.runtime === "ready" && vm ? "macOS Tahoe" : "";
  const ram = vm && vm.ram_mb ? vm.ram_mb : 0, used = vm && vm.working_set_mb ? vm.working_set_mb : 0;
  $("rt-mem").textContent = used ? gbText(used) : ram ? `Up to ${gbText(ram)}` : "–";
  const pct = ram && used ? Math.min(100, Math.round((used / ram) * 100)) : 0;
  $("rt-meter").style.width = pct + "%";
  $("rt-meter-track").setAttribute("aria-valuenow", String(pct));
  $("rt-meter-track").setAttribute("aria-valuetext", used ? `${gbText(used)} of ${gbText(ram)}` : "Not running");
  $("rt-uptime").textContent = live && vm && vm.uptime_ms ? fmtUptime(vm.uptime_ms) : "–";
  $("rt-open").textContent = state.runtime === "ready" ? String(state.running.size) : "–";
  $("rt-cpus").textContent = vm && vm.vcpus ? String(vm.vcpus) : "–";

  // Settings page copy
  $("rt-state").textContent = s.text;
  $("rt-mem-detail").textContent = used ? `${gbText(used)} in use of ${gbText(ram)}` : ram ? `Up to ${gbText(ram)} while Mac apps are open` : "";
  const awake = AWAKE.includes(state.runtime);
  const toggle = $("rt-toggle");
  toggle.textContent = awake ? "Sleep" : "Wake";
  toggle.disabled = state.runtime === "unreachable" || state.runtime === "not_installed";
  $("rt-stop").disabled = state.runtime === "unreachable" || state.runtime === "not_installed" || state.runtime === "stopped";

  // Banner for the two states where nothing else will work.
  const banner = $("banner");
  if (state.runtime === "unreachable") {
    banner.hidden = false;
    banner.innerHTML = `<div class="notice" data-tone="bad" role="alert">${ICON("error")}<div><b>WSM's background service isn't responding</b>
      Your apps are unchanged. Close and reopen WSM. If this keeps happening, save a diagnostic report from Settings once the service is back.
      <div class="actions"><button class="btn sm" id="retry-conn" type="button">Try again</button></div></div></div>`;
    $("retry-conn").onclick = () => { refreshRuntime(); refreshApps(); };
  } else banner.hidden = true;
}

// ---------- shelf ----------
function initials(name) { return (name || "?").trim().charAt(0).toUpperCase(); }
// Ask for the variant closest to what is drawn: the icon box is 64 CSS px, so 64 * devicePixelRatio
// device pixels (the service serves its 64/96/128/256 px entry that fits). No browser rescaling blur.
const iconPx = () => Math.min(256, Math.ceil(64 * (window.devicePixelRatio || 1)));
const iconUrl = (id, extra = "") => `${API}/api/apps/icon?id=${encodeURIComponent(id)}&size=${iconPx()}${extra}`;

function makeTile(app, firstPaint) {
  const node = $("tile-tpl").content.firstElementChild.cloneNode(true);
  node.dataset.id = app.id;
  node.querySelector(".tile-name").textContent = app.name;
  node.title = `${app.name} ${app.version || ""}`.trim();
  node.setAttribute("aria-label", app.name);
  const img = node.querySelector("img");
  img.src = iconUrl(app.id);
  img.onload = () => { img.hidden = false; node.querySelector(".fallback-icon")?.remove(); delete node.dataset.iconRetry; };
  img.onerror = () => {
    if (node.querySelector(".fallback-icon")) return;
    const f = document.createElement("span");
    f.className = "fallback-icon"; f.textContent = initials(app.name); f.setAttribute("aria-hidden", "true");
    img.hidden = true; img.after(f);
    node.dataset.iconRetry = String(Date.now() + 30000);
  };
  if (state.justInstalled.has(app.id)) { node.classList.add("added"); state.justInstalled.delete(app.id); }
  node.addEventListener("click", () => app.builtin ? addBuiltin(app) : openApp(app));
  node.addEventListener("contextmenu", (e) => { e.preventDefault(); if (!app.builtin) showMenu(e.clientX, e.clientY, app, node); });
  return node;
}

function syncTileState(node, app) {
  if (node.dataset.iconRetry && Date.now() >= Number(node.dataset.iconRetry)) {
    node.dataset.iconRetry = String(Date.now() + 30000);
    node.querySelector("img").src = iconUrl(app.id, `&t=${Date.now()}`);
  }
  const busy = state.busy.has(app.id);
  const running = state.running.has(app.name);
  node.toggleAttribute("data-busy", busy);
  node.toggleAttribute("data-running", running && !busy);
  const note = busy ? "Opening" : running ? "Open" : app.requires_arm64_translation ? "Apple silicon only" : app.version || "";
  const el = node.querySelector(".tile-note");
  if (el.textContent !== note) el.textContent = note;
  node.setAttribute("aria-label", `${app.name}${busy ? ", opening" : running ? ", open" : ""}`);
}

function installTile(job) {
  let node = document.querySelector(".tile.installing");
  if (!node) {
    node = document.createElement("div");
    node.className = "tile installing";
    node.setAttribute("role", "group");
    node.innerHTML = `<span class="tile-icon">${ICON("file").replace('class="i"', 'class="i" style="width:24px;height:24px"')}</span>
                      <span class="tile-name"></span><span class="meter" role="progressbar" aria-valuemin="0" aria-valuemax="100"><i></i></span><span class="tile-note"></span>`;
    $("shelf").appendChild(node);
  }
  const pct = Math.round(job.percent || 0);
  node.querySelector(".meter i").style.width = pct + "%";
  node.querySelector(".meter").setAttribute("aria-valuenow", String(pct));
  const name = (job.file || "App").replace(/\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$/i, "");
  node.querySelector(".tile-name").textContent = name;
  node.querySelector(".tile-note").textContent = job.stage || "Installing";
  node.setAttribute("aria-label", `Installing ${name}, ${pct}%`);
}

function renderApps() {
  const shelf = $("shelf");
  const installing = state.install && state.install.running;
  shelf.hidden = false;
  const libraryApps = state.apps.filter((app) => !SYSTEM_APP_IDS.has(app.id));
  $("count").hidden = libraryApps.length === 0;
  $("count").textContent = libraryApps.length;
  $("empty").hidden = libraryApps.length > 0 || !!installing || state.runtime === "unreachable";

  // Keyed update: tiles stay put when only their state changes.
  const firstPaint = !shelf.dataset.painted; shelf.dataset.painted = "1";
  const keep = new Set(libraryApps.map((a) => a.id));
  shelf.querySelectorAll(".tile[data-id]").forEach((n) => { if (!keep.has(n.dataset.id)) n.remove(); });
  libraryApps.forEach((app) => {
    let node = shelf.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (!node) {
      node = makeTile(app, firstPaint);
      shelf.insertBefore(node, shelf.querySelector(".tile.installing") || shelf.querySelector(".suggest-tile, .system-folder, .add-tile"));
    }
    syncTileState(node, app);
  });
  if (installing) installTile(state.install);
  else shelf.querySelector(".tile.installing")?.remove();

  // Apps that come with macOS, offered until they're in the library.
  for (const b of BUILTIN_APPS) {
    let s = shelf.querySelector(`.suggest-tile[data-builtin="${b.id}"]`);
    const show = !state.apps.some((a) => a.id === b.id) && !(installing && state.install.file === b.path.split("/").pop());
    if (!show) { s?.remove(); continue; }
    if (!s) {
      s = document.createElement("button");
      s.type = "button";
      s.className = "tile suggest-tile";
      s.dataset.builtin = b.id;
      s.innerHTML = `<span class="tile-icon">${b.icon}</span><span class="tile-name"></span><span class="tile-note">Add from macOS</span>`;
      s.querySelector(".tile-name").textContent = b.name;
      s.title = `Add ${b.name} to your apps`;
      s.setAttribute("aria-label", `Add ${b.name} from macOS`);
      s.onclick = () => addBuiltin(b);
    }
    shelf.appendChild(s);
  }
  renderSystemApps(shelf);
  let add = shelf.querySelector(".add-tile");
  if (!add) {
    add = document.createElement("button");
    add.type = "button";
    add.className = "tile add-tile";
    add.innerHTML = `<span class="tile-icon"><span class="add-box">${ICON("plus")}</span></span><span class="tile-name">Install app</span><span class="tile-note">or drop a file</span>`;
    add.onclick = addApp;
  }
  shelf.appendChild(add);
}

function renderSystemApps(shelf) {
  let folder = shelf.querySelector(".system-folder");
  if (!folder) {
    folder = document.createElement("button");
    folder.type = "button";
    folder.className = "tile system-folder";
    folder.setAttribute("aria-haspopup", "dialog");
    folder.setAttribute("aria-label", `System Apps, ${SYSTEM_APPS.length} apps`);
    folder.innerHTML = `<span class="tile-icon"><span class="folder-preview"></span></span><span class="tile-name">System Apps</span><span class="tile-note">${SYSTEM_APPS.length} apps</span>`;
    for (const app of SYSTEM_APPS.slice(0, 4)) {
      const mini = document.createElement("span");
      mini.className = "folder-mini";
      const img = document.createElement("img"), fallback = document.createElement("span");
      img.alt = ""; fallback.textContent = initials(app.name);
      img.onload = () => { img.hidden = false; fallback.hidden = true; };
      img.onerror = () => { img.hidden = true; fallback.hidden = false; };
      img.src = iconUrl(app.id);
      mini.dataset.id = app.id; mini.append(img, fallback);
      folder.querySelector(".folder-preview").appendChild(mini);
    }
    folder.onclick = () => $("system-apps").showModal();
  }
  shelf.insertBefore(folder, shelf.querySelector(".add-tile"));
  for (const app of SYSTEM_APPS) {
    const registered = state.apps.find((entry) => entry.id === app.id);
    const visible = registered || { ...app, builtin: true };
    let tile = $("system-apps-grid").querySelector(`.tile[data-id="${app.id}"]`);
    // Replace the initial shortcut once its real icon and launch entry arrive.
    if (tile && tile.dataset.registered !== String(!!registered)) { tile.remove(); tile = null; }
    if (!tile) {
      tile = makeTile(visible, false);
      tile.dataset.registered = String(!!registered);
      $("system-apps-grid").appendChild(tile);
    }
    syncTileState(tile, visible);
    const mini = folder.querySelector(`.folder-mini[data-id="${app.id}"]`);
    if (registered && mini && !mini.dataset.registered) {   // only the first four have a preview
      mini.dataset.registered = "1";
      mini.querySelector("img").src = iconUrl(app.id, "&ready=1");
    }
  }
}

async function openApp(app) {
  if (state.busy.has(app.id)) return;
  state.busy.add(app.id); renderApps();
  try {
    const r = await api("/api/apps/launch", { method: "POST", body: app.id });
    if (r.ok === false) toast(r.error || `${app.name} couldn't open.`, "bad");
    else if (r.hint) toast(r.hint);
  } catch { toast(NO_SERVICE, "bad"); }
  // Show "Opening" until its window appears (or give up after a while).
  const t0 = Date.now();
  let checked = false;
  const wait = setInterval(async () => {
    if (state.running.has(app.name)) { clearInterval(wait); state.busy.delete(app.id); renderApps(); return; }
    // No window after a while: ask macOS why instead of waiting in silence (#155).
    if (!checked && Date.now() - t0 > 20000) {
      checked = true;
      try {
        const c = await api("/api/apps/check", { method: "POST", body: app.id });
        if (state.running.has(app.name)) return;
        if (c.ok && c.reason && c.reason !== "running") {
          clearInterval(wait); state.busy.delete(app.id); renderApps();
          toast(c.message || `${app.name} didn't open.`, "bad");
          return;
        }
        if (c.ok && c.message) toast(c.message);
      } catch {}
    }
    if (Date.now() - t0 > 45000) { clearInterval(wait); state.busy.delete(app.id); renderApps(); }
  }, 400);
}

// ---------- installing ----------
async function addApp() {
  const pick = await api("/api/dialog/pick-app", { method: "POST" }).catch(() => ({ ok: false }));
  if (!pick.ok) return;
  installFile(pick.path);
}

const BUILTIN_APPS = [
  {
    id: "com.apple.Safari", name: "Safari", path: "/Applications/Safari.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="sf-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1ec8ff"/><stop offset="1" stop-color="#1a6dff"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="#fff"/>
      <circle cx="32" cy="32" r="22" fill="url(#sf-g)"/>
      <path d="M44 20 L35 35 L29 29 Z" fill="#ff3b30"/><path d="M20 44 L29 29 L35 35 Z" fill="#fff"/>
    </svg>`,
  },
  {
    // Sign in with an Apple ID there; apps downloaded from it join this library by themselves.
    id: "com.apple.AppStore", name: "App Store", path: "/System/Applications/App Store.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="as-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1dc0fb"/><stop offset="1" stop-color="#1a74f0"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="url(#as-g)"/>
      <g stroke="#fff" stroke-width="4.5" stroke-linecap="round" fill="none">
        <path d="M27 17 L42 43"/><path d="M37 17 L22 43"/><path d="M17 38 H47"/>
      </g>
    </svg>`,
  },
];

async function addBuiltin(b) {
  if (state.install && state.install.running) { toast("Another app is being added. One moment."); return; }
  let r;
  try { r = await api("/api/apps/add-builtin", { method: "POST", body: b.path }); }
  catch { toast(NO_SERVICE, "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't add ${b.name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 5, stage: "Getting ready", file: b.path.split("/").pop() };
  renderApps();
  pollInstall();
}

async function installFile(path) {
  const name = path.split(/[\\/]/).pop();
  let r;
  try { r = await api("/api/apps/install", { method: "POST", body: path }); }
  catch { toast(NO_SERVICE, "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't install ${name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 2, stage: "Getting ready", file: name };
  renderApps();
  pollInstall();
}

// Installs can also start from File Explorer, so the library always watches for them.
let installTimer;
async function pollInstall() {
  clearTimeout(installTimer);
  let s;
  try { s = await api("/api/apps/install/status"); } catch { s = null; }
  if (s && s.job) {
    const wasRunning = state.install && state.install.running;
    if (s.running) { state.install = s; renderApps(); }
    else if (s.done && s.job !== state.lastJobSeen && (wasRunning || state.lastJobSeen)) {
      state.install = null;
      if (s.ok) {
        s.apps.forEach((a) => { state.justInstalled.add(a.id); });
        const names = s.apps.map((a) => a.name).join(", ");
        if (s.opens === false) {
          // Picked up by itself (an App Store download): it's in the library and Start menu now.
          toast(`${names} was added to your apps.`, "ok");
        } else {
          toast(`${names} is installed and opening.`, "ok");
          s.apps.forEach((a) => state.busy.add(a.id));
          setTimeout(() => s.apps.forEach((a) => { state.busy.delete(a.id); renderApps(); }), 8000);
        }
      } else toast(s.error || "Couldn't install the app.", "bad");
      await refreshApps();
    }
    if (s.done) state.lastJobSeen = s.job;
  } else if (s && !state.lastJobSeen) state.lastJobSeen = -1;
  installTimer = setTimeout(pollInstall, state.install && state.install.running ? 500 : 2000);
}

// Drop a Mac app anywhere on the window to install it. The page can't see file paths, so it
// hands the files to WSM's window, which posts the real path back.
window.chrome?.webview?.addEventListener("message", (e) => {
  if (e.data?.installPath) installFile(e.data.installPath);
  if (e.data?.type !== "runtimePassword") return;
  const message = $("password-message");
  if (e.data.action === "capabilities") {
    $("macos-account-settings").hidden = !e.data.ok;
  } else if (e.data.action === "get") {
    if (!isSettingsOpen()) return;
    if (e.data.ok) {
      $("runtime-password").value = e.data.password;
      $("runtime-password").type = "text";
      $("show-runtime-password").textContent = "Hide";
      message.textContent = "";
    } else message.textContent = e.data.message || "Password is unavailable.";
  } else if (e.data.action === "set") {
    $("save-runtime-password").disabled = false;
    message.textContent = e.data.ok ? "Password updated." : (e.data.message || "Password could not be changed.");
    if (e.data.ok) {
      $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
      $("password-change-form").hidden = true; $("change-runtime-password").setAttribute("aria-expanded", "false");
      $("runtime-password").value = ""; $("runtime-password").type = "password";
      $("show-runtime-password").textContent = "Show";
    }
  }
});
window.chrome?.webview?.postMessage("runtime-password:capabilities");
let dragDepth = 0;
document.addEventListener("dragenter", (e) => { e.preventDefault(); dragDepth++; document.body.classList.add("dropping"); });
document.addEventListener("dragover", (e) => e.preventDefault());
document.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; document.body.classList.remove("dropping"); } });
document.addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  document.body.classList.remove("dropping");
  const files = e.dataTransfer?.files;
  if (files?.length && window.chrome?.webview?.postMessageWithAdditionalObjects)
    window.chrome.webview.postMessageWithAdditionalObjects("install", files);
  else if (files?.length) toast("Drop files on the WSM window to install them.");
});

// ---------- context menu ----------
function showMenu(x, y, app, trigger) {
  const m = $("menu");
  state.menuFor = app; state.menuTrigger = trigger || null;
  m.hidden = false;
  m.style.left = Math.max(8, Math.min(x, innerWidth - m.offsetWidth - 8)) + "px";
  m.style.top = Math.max(8, Math.min(y, innerHeight - m.offsetHeight - 8)) + "px";
  m.querySelector("button").focus();
}
function hideMenu(restoreFocus) {
  const t = state.menuTrigger;
  $("menu").hidden = true; state.menuFor = null; state.menuTrigger = null;
  if (restoreFocus && t) t.focus();
}
$("menu").addEventListener("keydown", (e) => {
  const items = [...$("menu").querySelectorAll("button")], i = items.indexOf(document.activeElement);
  if (e.key === "ArrowDown") { items[(i + 1) % items.length].focus(); e.preventDefault(); }
  else if (e.key === "ArrowUp") { items[(i - 1 + items.length) % items.length].focus(); e.preventDefault(); }
  else if (e.key === "Tab") { hideMenu(true); e.preventDefault(); }
});
$("menu").addEventListener("click", async (e) => {
  const act = e.target.closest("button")?.dataset.act, app = state.menuFor;
  hideMenu(act !== "remove");
  if (!app) return;
  if (act === "open") openApp(app);
  if (act === "remove") {
    if (!(await confirmDialog(`Uninstall ${app.name}?`, "The app is removed from macOS and from Start. Its documents in your Windows folders are not touched.", "Uninstall"))) return;
    await api("/api/apps/remove", { method: "POST", body: app.id });
    toast(`Uninstalled ${app.name}.`);
    refreshApps();
  }
});
document.addEventListener("click", (e) => { if (!$("menu").contains(e.target)) hideMenu(); });

// In-page confirmation, resolves true on the confirm button.
function confirmDialog(title, text, okLabel = "OK") {
  const d = $("confirm");
  $("confirm-title").textContent = title; $("confirm-text").textContent = text; $("confirm-ok").textContent = okLabel;
  return new Promise((resolve) => {
    d.addEventListener("close", () => resolve(d.returnValue === "ok"), { once: true });
    d.returnValue = "cancel";
    d.showModal();
    $("confirm-cancel").focus();
  });
}

// ---------- views ----------
// One shell, several pages. #settings, #desktop, #files ... deep-link to a page (WsmManager.exe --settings uses #settings).
const VIEWS = ["library", "desktop", "running", "files", "developer", "snapshots", "performance", "network", "settings"];
let currentView = "library";
const viewEl = (v) => (v === "settings" ? $("settings") : $("view-" + v));
function isSettingsOpen() { return currentView === "settings"; }
function resetPasswordUi() {
  $("runtime-password").value = ""; $("runtime-password").type = "password";
  $("show-runtime-password").textContent = "Show";
  $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
  $("password-change-form").hidden = true; $("change-runtime-password").setAttribute("aria-expanded", "false"); $("password-message").textContent = "";
}
function showView(v, focus = true) {
  if (!VIEWS.includes(v)) v = "library";
  const was = currentView; currentView = v;
  VIEWS.forEach((n) => { viewEl(n).hidden = n !== v; });
  $("settings").classList.toggle("open", v === "settings");
  document.querySelectorAll(".nav button").forEach((b) => (b.dataset.view === v ? b.setAttribute("aria-current", "page") : b.removeAttribute("aria-current")));
  $("main").scrollTop = 0;
  if (was === "settings" && v !== "settings") resetPasswordUi();
  if (focus) viewEl(v).querySelector("h1").focus({ preventScroll: true });
  try { history.replaceState(null, "", v === "library" ? location.pathname + location.search : "#" + v); } catch {}
  if (v === "settings") { refreshClipboard(); refreshHotkeys(); refreshShell(); refreshNotify(); refreshLinks(); refreshSecond(); refreshGpu(); refreshAutoStart(); refreshUsbDevices(); refreshUpdate(); refreshGuest(); refreshUiScale(); }
  if (v === "desktop") { refreshDesktop(); refreshSession(); } else if (was === "desktop") sessHidePassword();
  if (v === "performance") { refreshProfiles(); refreshResources(); refreshHostUse(); refreshIdleShutdown(); refreshHost(); renderPerf(); }
  if (v === "running") refreshRunning(); else clearTimeout(runningPoll);
  if (v === "files") refreshShare();
  if (v === "developer") { refreshDev(); refreshAgents(); }
  if (v === "snapshots") refreshSnapshots();
  if (v === "network") refreshNetwork();
}
document.querySelectorAll(".nav button").forEach((b) => (b.onclick = () => showView(b.dataset.view)));
window.addEventListener("hashchange", () => { const h = location.hash.slice(1); if (VIEWS.includes(h) && h !== currentView) showView(h, false); });
document.addEventListener("keydown", (e) => {
  if (e.key !== "Escape" || hkCapture) return;
  if (!$("menu").hidden) hideMenu(true);
});

function setSwitch(btn, on) {
  btn.setAttribute("aria-checked", String(!!on));
  const label = $(btn.id.replace(/-toggle$/, "") + "-state") || $(btn.id + "-state");
  if (label) label.textContent = on ? "On" : "Off";
}
const isOn = (btn) => btn.getAttribute("aria-checked") === "true";

async function restartRuntime() {
  await api("/api/vm/start", { method: "POST" }).catch(() => {});
  refreshRuntime();
}
$("rt-toggle").onclick = async () => {
  const awake = AWAKE.includes(state.runtime);
  await api(awake ? "/api/vm/sleep" : "/api/vm/start", { method: "POST" }).catch(() => toast(NO_SERVICE, "bad"));
  refreshRuntime();
};
$("rt-stop").onclick = async () => {
  if (!(await confirmDialog("Shut down macOS?", "Open Mac apps will close. Opening an app starts macOS again.", "Shut down"))) return;
  const r = await api("/api/vm/stop", { method: "POST" }).catch(() => ({ ok: false }));
  if (!r.ok) toast(r.error || "Couldn't shut down the runtime.", "bad");
  refreshRuntime();
};

// ---------- graphics card (experimental) ----------
// GET/POST /api/settings/gpu: { selected: "" | "vendor:device", adapters: [{name, id, experimental}] }. Hidden on an older daemon.
let gpuLoaded = null;
async function refreshGpu() {
  let r;
  try { r = await api("/api/settings/gpu"); } catch { return; }
  if (!r || !Array.isArray(r.adapters) || r.adapters.length < 2) { $("gpu-row").hidden = true; return; }   // one card: nothing to choose
  gpuLoaded = r;
  const sel = $("gpu-select"); sel.replaceChildren();
  const add = (v, t) => { const o = document.createElement("option"); o.value = v; o.textContent = t; sel.appendChild(o); };
  add("", "Auto");
  r.adapters.forEach((a) => add(a.id, a.name + (a.experimental ? " (experimental)" : "")));
  sel.value = r.adapters.some((a) => a.id === r.selected) ? r.selected : "";
  const cur = r.adapters.find((a) => a.id === r.selected);
  $("gpu-note").textContent = cur && cur.experimental ? "This card may render incorrectly: macOS can stay black. Choose Auto to go back." : "Auto uses the best card. Other cards, especially AMD, may render incorrectly.";
  $("gpu-row").hidden = false;
}
$("gpu-select").onchange = async () => {
  const sel = $("gpu-select"), want = sel.value;
  const a = gpuLoaded && gpuLoaded.adapters.find((x) => x.id === want);
  if (a && a.experimental && !(await confirmDialog("Use " + a.name + "?", "This card is experimental: macOS may stay black on it. You can switch back to Auto here.", "Use it"))) { await refreshGpu(); return; }
  let r;
  try { r = await api("/api/settings/gpu", { method: "POST", body: want || "auto" }); } catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the graphics card.", "bad"); await refreshGpu(); return; }
  await refreshGpu();
  if (r.restart_needed && await confirmDialog("Restart macOS now?", "The new graphics card is used after a restart. Open Mac apps will close.", "Restart")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting.");
  } else if (r.restart_needed) toast("Saved. It applies the next time macOS starts.");
  else toast("Saved.");
};

// ---------- runtime resources (memory, CPU cores) ----------
let resourcesLoaded = null;
async function refreshResources() {
  let r;
  try { r = await api("/api/settings/resources"); } catch { return; }
  if (!r || !r.cpus) { $("resources-row").hidden = true; return; }
  resourcesLoaded = r;
  if (profiles && profiles.enabled) { $("resources-row").hidden = true; return; }   // the profiles decide the size then
  const mem = $("res-memory"), cpu = $("res-cpus");
  mem.replaceChildren(); cpu.replaceChildren();
  const memChoices = new Set([4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536, r.memory_mib]);
  [...memChoices].filter((m) => m >= 4096 && (m <= r.max_mib || m === r.memory_mib)).sort((a, b) => a - b).forEach((m) => {
    const o = document.createElement("option"); o.value = m;
    o.textContent = `${(m / 1024).toFixed(m % 1024 ? 1 : 0)} GB` + (m === 5120 ? " (default)" : "");
    mem.appendChild(o);
  });
  const cpuChoices = new Set([2, 4, 6, 8, 10, 12, 14, 16, r.cpus]);
  [...cpuChoices].filter((c) => c >= 2 && (c <= r.max_cpus || c === r.cpus)).sort((a, b) => a - b).forEach((c) => {
    const o = document.createElement("option"); o.value = c;
    o.textContent = `${c}` + (c === 4 ? " (default)" : "");
    cpu.appendChild(o);
  });
  mem.value = String(r.memory_mib); cpu.value = String(r.cpus);
  $("res-apply").disabled = true;
  $("resources-note").textContent = `This PC has ${(r.host_mib / 1024).toFixed(0)} GB and ${r.host_cpus} cores.`;
  $("resources-row").hidden = false;
}
const resourcesChanged = () => {
  if (!resourcesLoaded) return;
  $("res-apply").disabled = Number($("res-memory").value) === resourcesLoaded.memory_mib && Number($("res-cpus").value) === resourcesLoaded.cpus;
};
$("res-memory").onchange = resourcesChanged;
$("res-cpus").onchange = resourcesChanged;
$("res-apply").onclick = async () => {
  const b = $("res-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/resources", { method: "POST", body: `${$("res-cpus").value} ${$("res-memory").value}` }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the runtime's resources.", "bad"); await refreshResources(); return; }
  await refreshResources();
  if (r.restart_needed && await confirmDialog("Restart macOS now?", "The new memory and cores are used after a restart. Open Mac apps will close.", "Restart")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting with the new resources.");
  } else if (r.restart_needed) {
    toast("Saved. The new resources apply the next time macOS starts.");
  } else toast("Saved.");
};

// ---------- resource profiles (lean / Mac desktop sizes) ----------
// GET/POST /api/settings/resource-profiles, GET /api/vm/profile. A daemon without them keeps the whole section hidden.
let profiles = null, profileJob = null, profileSaveTimer = null, profileDirty = false;
const profileText = (s) => s ? `${(s.memory_mib / 1024).toFixed(s.memory_mib % 1024 ? 1 : 0)} GB, ${s.cpus} CPUs` : "–";
const PROFILE_NAMES = { lean: "Lean", desktop: "Mac desktop", custom: "Custom" };
const JOB_TEXT = { shutting_down: "Shutting macOS down", starting: "Starting macOS with more resources", waiting_ready: "Waiting for macOS to be ready", opening_desktop: "Opening the Mac desktop" };
async function refreshProfiles() {
  let p;
  try { p = await api("/api/vm/profile"); } catch { return; }
  if (!p || typeof p.enabled !== "boolean") { profiles = null; $("profiles-group").hidden = true; $("rt-profile-row").hidden = true; return; }
  if (p.transition && JOB_TEXT[p.transition.state] && !profileJob) trackProfileRestart();      // a restart started elsewhere (hotkey, CLI)
  if (profileDirty && profiles) p.profiles = profiles.profiles;                               // unsaved stepper changes win over the poll
  profiles = p;
  renderProfiles();
}
function renderProfiles() {
  const p = profiles; if (!p) return;
  $("profiles-group").hidden = false;
  setSwitch($("profiles-toggle"), p.enabled);
  $("profile-lean-row").hidden = $("profile-desktop-row").hidden = $("profile-limits-row").hidden = !p.enabled;
  const h = p.host;
  const gb = (m) => `${(m / 1024).toFixed(m % 1024 ? 1 : 0)} GB`;
  for (const k of ["lean", "desktop"]) {
    const s = p.profiles[k];
    $(`${k}-cpus`).textContent = String(s.cpus);
    $(`${k}-mem`).textContent = gb(s.memory_mib);
    document.querySelectorAll(`.stepper .btn[data-p="${k}"]`).forEach((b) => {
      const d = Number(b.dataset.d), key = b.dataset.k;
      b.disabled = key === "cpus" ? (d < 0 ? s.cpus <= h.min_cpus : s.cpus >= h.max_cpus) : (d < 0 ? s.memory_mib <= h.min_memory_mib : s.memory_mib >= h.max_memory_mib);
    });
  }
  $("profile-limits").textContent = `This PC has ${gb(h.memory_mib)} of memory and ${h.cpus} logical cores. Choose ${h.min_cpus} to ${h.max_cpus} cores and ${gb(h.min_memory_mib)} to ${gb(h.max_memory_mib)} (half of this PC's memory at most).` +
    (p.restart_pending ? " The running macOS keeps its size until it restarts." : "");
  const row = $("rt-profile-row");
  row.hidden = !p.enabled;
  if (p.enabled) $("rt-profile").textContent = p.active ? `${PROFILE_NAMES[p.active.name] || p.active.name} · ${profileText(p.active)}` + (p.restart_pending ? " · changes at next start" : "") : `Next start: ${PROFILE_NAMES[p.next_start.name] || p.next_start.name} · ${profileText(p.next_start)}`;
  $("rt-profile").title = p.enabled ? `Lean ${profileText(p.profiles.lean)}; Mac desktop ${profileText(p.profiles.desktop)}` : "";
  if (!p.enabled) $("resources-row").hidden = !resourcesLoaded ? true : false;
  else $("resources-row").hidden = true;
}
$("profiles-toggle").onclick = async () => {
  const b = $("profiles-toggle"); const on = !isOn(b);
  b.disabled = true;
  try {
    const r = await api("/api/settings/resource-profiles", { method: "POST", body: JSON.stringify({ enabled: on }) });
    if (!r.ok) toast(r.error || "Couldn't change the setting.", "bad");
    else toast(on ? "Resource profiles are on. They apply the next time macOS starts." : "Resource profiles are off. Your own sizes return the next time macOS starts.");
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false;
  await refreshProfiles(); refreshResources();
};
document.querySelectorAll(".stepper .btn").forEach((b) => (b.onclick = () => {
  if (!profiles) return;
  const s = profiles.profiles[b.dataset.p], key = b.dataset.k, d = Number(b.dataset.d);
  s[key] += key === "cpus" ? d : d * 1024;                               // one core, or 1 GB, per step
  const h = profiles.host;
  s.cpus = Math.min(h.max_cpus, Math.max(h.min_cpus, s.cpus));
  s.memory_mib = Math.min(h.max_memory_mib, Math.max(h.min_memory_mib, s.memory_mib));
  if (profiles.profiles.desktop.cpus < profiles.profiles.lean.cpus) profiles.profiles.desktop.cpus = profiles.profiles.lean.cpus;
  if (profiles.profiles.desktop.memory_mib < profiles.profiles.lean.memory_mib) profiles.profiles.desktop.memory_mib = profiles.profiles.lean.memory_mib;
  renderProfiles();
  profileDirty = true;
  clearTimeout(profileSaveTimer);                                        // save once the user stops clicking
  profileSaveTimer = setTimeout(async () => {
    let r;
    try { r = await api("/api/settings/resource-profiles", { method: "POST", body: JSON.stringify({ lean: profiles.profiles.lean, desktop: profiles.profiles.desktop }) }); } catch { r = { ok: false }; }
    profileDirty = false;
    toast(r.ok ? "Saved. The new sizes apply the next time macOS starts." : (r.error || "Couldn't save the sizes."), r.ok ? "" : "bad");
    refreshProfiles();
  }, 700);
}));
// A restart for the desktop profile runs in the daemon (clean shutdown, start, wait for ready, open the desktop).
function trackProfileRestart() {
  if (profileJob) return;
  profileJob = true;
  const bar = $("desktop-bar");
  const poll = async () => {
    let p;
    try { p = await api("/api/vm/profile"); } catch { setTimeout(poll, 2500); return; }       // the daemon may be busy; keep waiting
    const st = p && p.transition ? p.transition.state : "idle";
    if (JOB_TEXT[st]) {
      bar.hidden = false; delete bar.dataset.sig;
      bar.innerHTML = `<div class="notice" data-tone="info">${ICON("desktop")}<div><b>Restarting macOS with more resources</b><span role="status"> ${JOB_TEXT[st]}… Open Mac apps are closed.</span></div></div>`;
      setTimeout(poll, 2000);
      return;
    }
    profileJob = null;
    bar.hidden = true;
    if (st === "failed") toast((p.transition.error || "macOS couldn't restart.") + " The Mac desktop was not opened.", "bad");
    profiles = p; renderProfiles();
    refreshDesktop(); refreshRuntime();
  };
  poll();
}


// ---------- Snapshots & backups (restore points, clones, which Mac is active) ----------
// GET/POST /api/snapshots, GET /api/snapshots/space, GET /api/vms, POST /api/vm/clone, POST /api/vm/activate.
// A daemon without them keeps the section hidden. One background job at a time, polled while it runs.
let snap = null, snapSpace = null, snapVms = null, snapPoll = null, snapJobSeen = "";
const bytesText = (b) => b >= 1024 ** 3 ? `${(b / 1024 ** 3).toFixed(1)} GB` : `${Math.max(1, Math.round(b / 1048576))} MB`;
const snapDate = (t) => new Date(t * 1000).toLocaleString([], { dateStyle: "medium", timeStyle: "short" });
const SNAP_REASON = { update: "Before update", repair: "Before repair", restore: "Before restore", risky: "Before a risky change" };
async function refreshSnapshots() {
  let s, sp, v;
  try { [s, sp, v] = await Promise.all([api("/api/snapshots"), api("/api/snapshots/space"), api("/api/vms")]); } catch { return; }
  if (!s || s.ok !== true || !Array.isArray(s.points) || !sp || sp.ok !== true) { snap = null; $("snap-group").hidden = true; $("snap-unavailable").hidden = false; $("snap-create").disabled = true; return; }
  snap = s; snapSpace = sp; snapVms = v && Array.isArray(v.vms) ? v.vms : [];
  renderSnapshots();
  clearTimeout(snapPoll);
  if (s.job && s.job.state === "running" && currentView === "snapshots") snapPoll = setTimeout(refreshSnapshots, 1000);
}
function renderSnapshots() {
  const s = snap, sp = snapSpace; if (!s) return;
  $("snap-group").hidden = !s.installed; $("snap-unavailable").hidden = !!s.installed;
  const job = s.job || {}, running = job.state === "running";
  // job banner
  $("snap-job-row").hidden = !running && !(job.state === "error");
  const jr = $("snap-job-row");
  if (running) {
    jr.dataset.tone = "info";
    $("snap-job-title").textContent = ({ create: "Creating a restore point", restore: "Restoring", delete: "Deleting a restore point", clone: "Cloning the Mac", activate: "Switching Macs" })[job.op] || "Working";
    $("snap-job-text").textContent = " " + (job.message || "") + (job.percent >= 0 && job.percent < 100 ? ` ${Math.round(job.percent)}%` : "") + ". Keep WSM open.";
    const bar = $("snap-job-bar"); bar.classList.toggle("working", !(job.percent >= 0));
    bar.firstElementChild.style.width = job.percent >= 0 ? `${job.percent}%` : "";
  } else if (job.state === "error") {
    jr.dataset.tone = "bad"; $("snap-job-title").textContent = "That didn't work"; $("snap-job-text").textContent = " " + (job.error || "Unknown error.");
    $("snap-job-bar").classList.remove("working"); $("snap-job-bar").firstElementChild.style.width = "0";
  }
  if (job.state === "done" && snapJobSeen !== String(job.finished || job.op + job.message)) { snapJobSeen = String(job.finished || job.op + job.message); if (job.op) toast("Done.", "ok"); }
  // space
  const used = sp.disk_file_bytes, free = sp.free_bytes;
  $("snap-space-note").textContent = `The Mac's disk takes ${bytesText(used)}. ${bytesText(free)} is free on this drive.`;
  const m = $("snap-meter"); m.style.width = `${Math.min(100, Math.round(used / Math.max(1, used + free) * 100))}%`; m.classList.toggle("low", free < sp.reserve_bytes * 2);
  $("snap-space-detail").textContent = s.points.length
    ? `Restore points keep older data, so the disk grows as you change files: about ${bytesText(sp.points_estimate_bytes)} so far across ${s.points.length} point${s.points.length === 1 ? "" : "s"}. Deleting a point makes room inside the disk for new data; it does not give space back to Windows.`
    : "A new restore point needs almost no space now. The disk grows as you change files afterwards.";
  const blocked = [!sp.can_create && sp.create_blocked_reason, s.journal_pending && "WSM is finishing an interrupted operation. The Mac starts again when it is done."].filter(Boolean);
  $("snap-blocked-row").hidden = !blocked.length; $("snap-blocked-text").textContent = blocked.join(" ");
  // controls
  const busy = running || s.journal_pending;
  $("snap-create").disabled = busy || !sp.can_create;
  $("snap-clone").disabled = busy || !sp.can_clone;
  $("snap-clone").title = sp.can_clone ? `Needs about ${bytesText(sp.clone_need_bytes + sp.reserve_bytes)} free` : sp.clone_blocked_reason;
  $("snap-clone-note").textContent = `Makes a full copy of the Mac as a second Mac with its own network identity, for experiments such as a beta Xcode. It needs about ${bytesText(sp.clone_need_bytes)} of free space plus the safety margin, and takes a while. The original is not changed.`;
  $("snap-keep").value = String(s.settings.max_auto);
  if (![...$("snap-keep").options].some((o) => o.value === String(s.settings.max_auto))) { const o = new Option(String(s.settings.max_auto), String(s.settings.max_auto)); $("snap-keep").add(o); $("snap-keep").value = o.value; }
  $("snap-reserve").value = String(s.settings.reserve_gb);
  if (![...$("snap-reserve").options].some((o) => o.value === String(s.settings.reserve_gb))) { const o = new Option(`${s.settings.reserve_gb} GB`, String(s.settings.reserve_gb)); $("snap-reserve").add(o); $("snap-reserve").value = o.value; }
  setSwitch($("snap-upd"), s.settings.auto_update); setSwitch($("snap-rep"), s.settings.auto_repair);
  // list
  const list = $("snap-list"); list.textContent = "";
  if (!s.points.length) { const e = document.createElement("p"); e.className = "snap-empty"; e.textContent = "No restore points yet."; list.append(e); }
  for (const p of s.points) {
    const row = document.createElement("div"); row.className = "row snap-item";
    const label = p.kind === "auto" ? (SNAP_REASON[p.reason] || "Automatic") : "Yours";
    const meta = [snapDate(p.created), p.in_image ? (p.grown_bytes ? `about +${bytesText(p.grown_bytes)} since` : "no growth yet") : "missing from the disk image"].join(" · ");
    const left = document.createElement("div");
    const t = document.createElement("div"); t.className = "t";
    const nm = document.createElement("span"); nm.textContent = p.name;
    const tg = document.createElement("span"); tg.className = "tag" + (p.kind === "auto" ? " quiet" : ""); tg.textContent = label;
    t.append(nm, tg);
    const d = document.createElement("div"); d.className = "d"; d.textContent = meta + (p.notes ? ` · ${p.notes}` : "");
    left.append(t, d);
    const ctl = document.createElement("div"); ctl.className = "ctl";
    const mk = (txt, cls, fn, aria) => { const b = document.createElement("button"); b.type = "button"; b.className = "btn sm " + cls; b.textContent = txt; b.disabled = busy || !p.in_image && txt !== "Delete"; b.setAttribute("aria-label", `${txt} ${p.name}`); b.onclick = fn; return b; };
    ctl.append(mk("Restore", "", () => snapRestore(p)), mk("Clone", "", () => snapCloneFrom(p)), mk("Export", "", () => snapExport(p)), mk("Delete", "danger", () => snapDelete(p)));
    row.append(left, ctl); list.append(row);
  }
  // Macs
  const vms = $("snap-vms"); vms.textContent = "";
  if (snapVms.length > 1) {
    for (const v of snapVms) {
      const row = document.createElement("div"); row.className = "row snap-item";
      const left = document.createElement("div");
      const t = document.createElement("div"); t.className = "t";
      const nm = document.createElement("span"); nm.textContent = v.label;
      t.append(nm);
      if (v.active) { const tg = document.createElement("span"); tg.className = "tag"; tg.textContent = "Active Mac"; t.append(tg); }
      const d = document.createElement("div"); d.className = "d"; d.textContent = `${bytesText(v.disk_bytes)} · network port ${v.ssh_port}` + (v.source ? ` · cloned from ${v.source}` : "");
      left.append(t, d);
      const ctl = document.createElement("div"); ctl.className = "ctl";
      if (!v.active) { const b = document.createElement("button"); b.type = "button"; b.className = "btn sm"; b.textContent = "Make active"; b.disabled = busy; b.setAttribute("aria-label", `Make ${v.label} the active Mac`); b.onclick = () => snapActivate(v); ctl.append(b); }
      row.append(left, ctl); vms.append(row);
    }
  }
  if ($("free-space")) $("free-space").title = s.points.length ? "Not available while restore points exist: it rewrites the disk and would discard them." : "Gives unused space inside macOS back to Windows. Runs the next time no Mac app is open.";
}
// Every action needs the Mac off: when it runs, ask once and let WSM shut it down cleanly first.
async function snapAsk(title, text, ok, extra) {
  const running = snap && snap.vm_running;
  const body = running ? text + " macOS is running: WSM shuts it down cleanly first and open Mac apps close. It starts again when you open an app." : text;
  if (!(await confirmDialog(title, body, ok))) return null;
  return { ...extra, shutdown_first: !!running };
}
async function snapPost(path, body) {
  let r;
  try { r = await api(path, { method: "POST", body: JSON.stringify(body) }); } catch { r = { ok: false, error: NO_SERVICE }; }
  if (!r.ok) toast(r.error || "That didn't work.", "bad");
  await refreshSnapshots();
  return r;
}
$("snap-create").onclick = async () => {
  const name = $("snap-name").value.trim() || "Restore point " + new Date().toLocaleDateString();
  const b = await snapAsk("Create a restore point?", "The Mac is saved exactly as it is now.", "Create", { action: "create", name, notes: $("snap-notes").value.trim() });
  if (!b) return;
  const r = await snapPost("/api/snapshots", b);
  if (r.ok) { $("snap-name").value = ""; $("snap-notes").value = ""; }
};
async function snapRestore(p) {
  const safe = snap.settings.safety_before_restore ? " WSM first saves today's state as \"Before restore\" so you can undo this." : " This can't be undone.";
  const b = await snapAsk("Restore this restore point?", `Changes since ${snapDate(p.created)} will be lost: files, apps and settings in macOS go back to \"${p.name}\".` + safe, "Restore", { action: "restore", seq: p.seq });
  if (b) await snapPost("/api/snapshots", b);
}
async function snapDelete(p) {
  const b = await snapAsk("Delete this restore point?", `\"${p.name}\" is removed. The Mac itself is not changed. The space is reused inside the disk, not returned to Windows.`, "Delete", { action: "delete", seq: p.seq });
  if (b) await snapPost("/api/snapshots", b);
}
async function snapCloneFrom(p) {
  const label = $("snap-clone-name").value.trim() || `${p.name} clone`;
  const b = await snapAsk(`Clone "${p.name}"?`, `A new Mac "${label}" is made from this restore point. It needs about ${bytesText(snapSpace.clone_need_bytes)} of free space and takes a while.`, "Clone", { label, from_seq: p.seq, compress: true });
  if (b) await snapPost("/api/vm/clone", b);
}
$("snap-clone").onclick = async () => {
  const label = $("snap-clone-name").value.trim() || "Clone";
  const b = await snapAsk("Clone this Mac?", `A copy of the Mac as it is now is made as "${label}". It needs about ${bytesText(snapSpace.clone_need_bytes)} of free space and takes a while.`, "Clone", { label, from_seq: 0, compress: true });
  if (b) { const r = await snapPost("/api/vm/clone", b); if (r.ok) $("snap-clone-name").value = ""; }
};
async function snapExport(p) {
  const dir = $("snap-bk-dir").value.trim();
  if (!dir) { toast("Enter a backup folder first (a USB drive or network folder).", "bad"); $("snap-bk-dir").focus(); return; }
  try { localStorage.setItem("wsm-backup-dir", dir); } catch {}
  const need = snapSpace && snapSpace.clone_need_bytes ? ` It needs up to ${bytesText(snapSpace.clone_need_bytes)} free there.` : "";
  const b = await snapAsk(`Export "${p.name}"?`, `A backup of this restore point is written to ${dir}.${need} Keep that drive connected until it finishes. If it stops, run it again and finished files are reused.`, "Export", { action: "export", seq: p.seq, dest: dir, compress: true });
  if (b) await snapPost("/api/snapshots", b);
}
$("snap-imp").onclick = async () => {
  const dir = $("snap-imp-dir").value.trim();
  if (!dir) { toast("Enter the backup folder to import.", "bad"); $("snap-imp-dir").focus(); return; }
  const b = await snapAsk("Import this backup?", `A new Mac is made from ${dir}. WSM checks every file against its checksum and needs about as much free space as the backup holds. Your current Mac is not changed.`, "Import", { action: "import", dir, label: "" });
  if (b) { const r = await snapPost("/api/snapshots", b); if (r.ok) $("snap-imp-dir").value = ""; }
};
try { const d = localStorage.getItem("wsm-backup-dir"); if (d) $("snap-bk-dir").value = d; } catch {}
async function snapActivate(v) {
  const b = await snapAsk(`Use "${v.label}" as your Mac?`, "WSM switches to this Mac. Your apps, files and the other Mac stay as they are and you can switch back here.", "Switch", { dir: v.dir });
  if (b) await snapPost("/api/vm/activate", b);
}
async function snapSetting(patch) {
  const r = await api("/api/snapshots", { method: "POST", body: JSON.stringify({ action: "settings", ...patch }) }).catch(() => ({ ok: false }));
  if (!r.ok) toast(r.error || "Couldn't save the setting.", "bad");
  refreshSnapshots();
}
$("snap-keep").onchange = () => snapSetting({ max_auto: Number($("snap-keep").value) });
$("snap-reserve").onchange = () => snapSetting({ reserve_gb: Number($("snap-reserve").value) });
$("snap-upd").onclick = () => snapSetting({ auto_update: !isOn($("snap-upd")) });
$("snap-rep").onclick = () => snapSetting({ auto_repair: !isOn($("snap-rep")) });

// ---------- WSM updates ----------
let updateState = null, updatePoll = null;
async function refreshUpdate() {
  let u;
  try { u = await api("/api/update/status"); } catch { return; }
  updateState = u;
  $("update-current").textContent = u.current || "";
  const b = $("update-action"), note = $("update-note");
  setSwitch($("update-auto"), !!u.automatic);
  b.disabled = !!(u.checking || u.installing);
  if (u.installing) { note.textContent = `Installing WSM ${u.latest}. WSM closes and opens again.`; b.textContent = "Updating"; }
  else if (u.checking) { note.textContent = "Checking for updates."; b.textContent = "Checking"; }
  else if (u.available) { note.textContent = `WSM ${u.latest} is available.` + (u.winget ? " It installs through winget." : ""); b.textContent = `Update to ${u.latest}`; }
  else if (u.error) { note.textContent = u.error; b.textContent = "Check now"; }
  else if (u.checked_at) { note.textContent = `Up to date. Checked ${new Date(u.checked_at * 1000).toLocaleString()}.`; b.textContent = "Check now"; }
  else { note.textContent = "Checks once a day."; b.textContent = "Check now"; }
  $("about").textContent = u.current ? `WSM ${u.current}` : "WSM";
  clearTimeout(updatePoll);
  if (u.checking && isSettingsOpen()) updatePoll = setTimeout(refreshUpdate, 1500);
}
$("update-action").onclick = async () => {
  if (updateState?.available) {
    if (!(await confirmDialog(`Install WSM ${updateState.latest} now?`, "macOS shuts down and WSM closes during the update. Save your work in Mac apps first.", "Install update"))) return;
    $("update-action").disabled = true;
    const r = await api("/api/update/install", { method: "POST" });
    if (!r.ok) toast(r.error || "The update couldn't be started.", "bad");
    else toast("Installing the update. WSM opens again when it's done.");
  } else {
    await api("/api/update/check", { method: "POST" });
  }
  refreshUpdate();
};
$("update-auto").onclick = async () => {
  const on = !isOn($("update-auto"));
  const r = await api("/api/update/auto", { method: "POST", body: on ? "on" : "off" });
  if (!r.ok) toast("Couldn't change the update setting.", "bad");
  refreshUpdate();
};

async function refreshUiScale() {
  let r;
  try { r = await api("/api/settings/ui-scale"); } catch { return; }
  $("ui-scale-select").value = r.setting;
  $("ui-scale-note").textContent = r.setting === "auto" ? `Auto uses Windows scaling (${r.scale}%).` : "How big Mac apps appear.";
}
$("ui-scale-select").onchange = async () => {
  const sel = $("ui-scale-select");
  sel.disabled = true;
  try {
    const r = await api("/api/settings/ui-scale", { method: "POST", body: sel.value });
    if (!r.ok) toast("Couldn't change the size.", "bad");
  } catch { toast("Couldn't change the size.", "bad"); }
  sel.disabled = false;
  refreshUiScale();
};

// ---------- host resource usage (Performance) ----------
// GET/POST /api/settings/host-usage (mode: balanced | low | unlimited), applied live to the macOS process. A daemon without it keeps the row hidden.
const HOSTUSE_NOTES = {
  balanced: "Full speed while you use a Mac window. Gentler on the rest of the PC when macOS sits in the background.",
  low: "macOS never takes more than about half of its cores, and a quarter in the background. Slower, quieter.",
  unlimited: "No limits. macOS may use all the cores it has whenever it wants.",
};
async function refreshHostUse() {
  let r; try { r = await api("/api/settings/host-usage"); } catch { r = null; }
  if (!r || !r.mode) { $("hostuse-row").hidden = true; return; }
  $("hostuse-row").hidden = false; setSeg($("hostuse"), r.mode);
  let note = HOSTUSE_NOTES[r.mode] || "";
  if (r.attached && r.mode !== "unlimited") note += r.background ? " Now in the background: limited to " + (r.cap_pct_of_vcpus ? r.cap_pct_of_vcpus + "% of its cores" : "normal use") + "." : " Now at full speed.";
  if (r.attached && !r.cpu_cap_supported && r.mode !== "unlimited") note += " Windows would not allow a CPU cap here; only the priority is lowered.";
  $("hostuse-note").textContent = note;
}
$("hostuse").querySelectorAll("button").forEach((b) => (b.onclick = async () => {
  try { await fetch(API + "/api/settings/host-usage", { method: "POST", body: b.dataset.v }); } catch { toast(NO_SERVICE, "bad"); return; }
  await refreshHostUse();
}));

async function refreshIdleShutdown() {
  let r;
  try { r = await api("/api/settings/idle-shutdown"); } catch { return; }
  setSwitch($("idle-shutdown-toggle"), !!r.enabled);
  if (r.host_mib && r.host_mib <= 8 * 1024 && !r.enabled)
    $("idle-shutdown-note").textContent = "Recommended on this PC. Shut macOS down after the last app closes.";
}
$("idle-shutdown-toggle").onclick = async () => {
  const b = $("idle-shutdown-toggle"); const on = !isOn(b);
  b.disabled = true;
  try {
    const r = await api("/api/settings/idle-shutdown", { method: "POST", body: on ? "on" : "off" });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false;
  refreshIdleShutdown();
};

async function refreshShell() {
  let r; try { r = await api("/api/settings/iconic-thumbnails"); } catch { r = null; }
  if (!r || r.enabled === undefined) { $("shell-section").hidden = true; return; }
  $("shell-section").hidden = false; setSwitch($("iconic-toggle"), !!r.enabled);
  let m; try { m = await api("/api/settings/audio-input"); } catch { m = null; }
  $("mic-row").hidden = !m || m.enabled === undefined;
  if (m && m.enabled !== undefined) {
    setSwitch($("mic-toggle"), !!m.enabled);
    $("mic-note").textContent = "Adds a second sound card to macOS with a microphone input. Applies the next time macOS starts." +
      (m.windows_consent === "denied" ? " Windows is blocking desktop apps from the microphone: allow it in Settings > Privacy > Microphone." : "");
  }
  let n; try { n = await api("/api/settings/native-resample"); } catch { n = null; }
  $("native-row").hidden = !n || n.enabled === undefined;
  if (n && n.enabled !== undefined) setSwitch($("native-toggle"), !!n.enabled);
}
$("mic-toggle").onclick = async () => {
  const b = $("mic-toggle"), on = !isOn(b); b.disabled = true;
  try { const r = await api("/api/settings/audio-input", { method: "POST", body: on ? "on" : "off" }); setSwitch(b, !!r.enabled); toast(r.enabled ? "Microphone card on. Restart macOS to use it." : "Microphone card off. Takes effect when macOS restarts.", "ok"); }
  catch { toast(NO_SERVICE, "bad"); }
  b.disabled = false;
};
$("native-toggle").onclick = async () => {
  const b = $("native-toggle"), on = !isOn(b); b.disabled = true;
  try { const r = await api("/api/settings/native-resample", { method: "POST", body: on ? "on" : "off" }); setSwitch(b, !!r.enabled); toast(r.enabled ? "Sharper scaling is on." : "Sharper scaling is off.", "ok"); }
  catch { toast(NO_SERVICE, "bad"); }
  b.disabled = false;
};
$("iconic-toggle").onclick = async () => {
  const b = $("iconic-toggle"), on = !isOn(b); b.disabled = true;
  try { const r = await api("/api/settings/iconic-thumbnails", { method: "POST", body: on ? "on" : "off" }); setSwitch(b, !!r.enabled); toast(r.enabled ? "WSM now draws taskbar previews." : "Windows draws taskbar previews.", "ok"); }
  catch { toast(NO_SERVICE, "bad"); }
  b.disabled = false;
};

// ---------- Settings: Notifications and Links (docs/notifications.md, docs/link-handoff.md) ----------
let notifyCfg = null, linkCfg = null;
async function refreshNotify() {
  try { notifyCfg = await api("/api/settings/notifications"); } catch { return; }
  if (notifyCfg.enabled === undefined) return;
  setSwitch($("notify-toggle"), notifyCfg.enabled);
  setSwitch($("notify-dnd-toggle"), notifyCfg.respect_focus_assist);
  setSwitch($("notify-body-toggle"), notifyCfg.show_body);
  const rules = new Map((notifyCfg.apps || []).map((r) => [r.bundle, r.mode]));
  const apps = state.apps.filter((a) => !SYSTEM_APP_IDS.has(a.id));
  const known = new Set(apps.map((a) => a.id));
  const rows = [...apps.map((a) => ({ id: a.id, name: a.name })), ...[...rules.keys()].filter((b) => !known.has(b)).map((b) => ({ id: b, name: b }))];
  $("notify-apps-list").innerHTML = rows.length ? rows.map((r) =>
    `<li><span class="rule">${esc(r.name)}</span><select data-bundle="${esc(r.id)}" aria-label="Notifications from ${esc(r.name)}"><option value="default">Show</option><option value="silent">Show without sound</option><option value="mute">Mute</option></select></li>`).join("")
    : '<li class="empty">Apps you install appear here.</li>';
  $("notify-apps-list").querySelectorAll("select").forEach((sel) => {
    sel.value = rules.get(sel.dataset.bundle) || "default";
    sel.onchange = async () => {
      const next = (notifyCfg.apps || []).filter((x) => x.bundle !== sel.dataset.bundle);
      if (sel.value !== "default") next.push({ bundle: sel.dataset.bundle, mode: sel.value });
      await saveNotify({ apps: next });
    };
  });
}
async function saveNotify(patch) {
  try {
    const r = await api("/api/settings/notifications", { method: "POST", body: JSON.stringify(patch) });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
  } catch { toast("Couldn't change the setting.", "bad"); }
  refreshNotify();
}
$("notify-toggle").onclick = () => saveNotify({ enabled: !isOn($("notify-toggle")) });
$("notify-dnd-toggle").onclick = () => saveNotify({ respect_focus_assist: !isOn($("notify-dnd-toggle")) });
$("notify-body-toggle").onclick = () => saveNotify({ show_body: !isOn($("notify-body-toggle")) });
$("notify-test").onclick = async () => {
  const b = $("notify-test"); b.disabled = true;
  try {
    const r = await api("/api/notify/test", { method: "POST", body: "{}" });
    $("notify-test-note").textContent = r.ok ? "Sent. If nothing appeared, check Windows Focus Assist and Settings > System > Notifications." : (r.error || "Couldn't send it.");
  } catch { $("notify-test-note").textContent = NO_SERVICE; }
  b.disabled = false;
};

async function refreshLinks() {
  try { linkCfg = await api("/api/settings/links"); } catch { return; }
  if (!Array.isArray(linkCfg.rules)) return;
  setSwitch($("links-m2w-toggle"), linkCfg.mac_to_windows);
  $("links-default").value = linkCfg.default || "windows";
  $("links-rules-list").innerHTML = linkCfg.rules.length ? linkCfg.rules.map((r, i) =>
    `<li><span class="rule">${esc(r.match)}<small>opens in ${r.target === "mac" ? "macOS" : "Windows"}</small></span><button class="btn sm" type="button" data-i="${i}" aria-label="Remove the rule for ${esc(r.match)}">Remove</button></li>`).join("")
    : '<li class="empty">No rules. Every link follows the default above.</li>';
  $("links-rules-list").querySelectorAll("button[data-i]").forEach((b) => (b.onclick = () => saveLinks({ rules: linkCfg.rules.filter((_, i) => i !== Number(b.dataset.i)) })));
}
async function saveLinks(patch, msg) {
  try {
    const r = await api("/api/settings/links", { method: "POST", body: JSON.stringify(patch) });
    if (!r.ok) { if (msg) msg.textContent = r.error || "Couldn't save."; toast("Couldn't change the setting.", "bad"); }
    else if (msg) msg.textContent = "";
  } catch { toast("Couldn't change the setting.", "bad"); }
  refreshLinks();
}
$("links-m2w-toggle").onclick = () => saveLinks({ mac_to_windows: !isOn($("links-m2w-toggle")) });
$("links-default").onchange = () => saveLinks({ default: $("links-default").value });
$("links-form").onsubmit = (e) => {
  e.preventDefault();
  const host = $("links-host").value.trim().toLowerCase().replace(/^https?:\/\//, "").replace(/\/.*$/, "");
  const msg = $("links-msg");
  if (!/^[a-z0-9.*=-]+$/.test(host) || !host.includes(".")) { msg.textContent = "Enter a site like github.com."; return; }
  const rules = (linkCfg.rules || []).filter((r) => r.match !== host).concat([{ match: host, target: $("links-target").value }]);
  $("links-host").value = "";
  saveLinks({ rules }, msg);
};


async function refreshSecond() {
  let r; try { r = await api("/api/settings/second-display"); } catch { return; }
  if (!r.settings) return;
  setSwitch($("second-toggle"), r.settings.enabled);
}
$("second-toggle").onclick = async () => {
  const b = $("second-toggle"); const on = !isOn(b); b.disabled = true;
  try {
    const r = await api("/api/settings/second-display", { method: "POST", body: JSON.stringify({ enabled: on }) });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
    else $("second-note").textContent = "Saved. macOS needs to restart to apply it: shut it down, then open any Mac app.";
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false; refreshSecond();
};

async function refreshAutoStart() {
  try {
    const r = await api("/api/settings/auto-start");
    setSwitch($("auto-start-toggle"), !!r.enabled);
  } catch { toast("Couldn't read startup settings.", "bad"); }
}
$("auto-start-toggle").onclick = async () => {
  const b = $("auto-start-toggle"); const enabled = !isOn(b);
  b.disabled = true;
  try {
    const r = await api("/api/settings/auto-start", { method: "POST", body: enabled ? "on" : "off" });
    if (!r.ok) toast("Couldn't change startup settings.", "bad");
    await refreshAutoStart();
  } catch { toast("Couldn't change startup settings.", "bad"); }
  finally { b.disabled = false; }
};

function usbMessage(list, text) { const p = document.createElement("p"); p.textContent = text; list.replaceChildren(p); }
async function refreshUsbDevices() {
  const list = $("usb-devices");
  usbMessage(list, "Looking for Apple USB devices.");
  try {
    const r = await api("/api/usb/devices");
    if (!r.ok) { usbMessage(list, r.error || "USB support is unavailable."); return; }
    list.replaceChildren();
    if (!r.devices.length) { usbMessage(list, "No iPhone, iPad or USB Bluetooth adapter found."); return; }
    for (const d of r.devices) {
      const row = document.createElement("div");
      const name = document.createElement("span");
      const hex = (n) => (n ?? 0x05ac).toString(16).padStart(4, "0");
      name.textContent = `${d.kind === "bluetooth" ? "Bluetooth adapter" : "Apple device"} · ${hex(d.vendor)}:${hex(d.product)} · ${d.bus}:${d.address}`;
      const button = document.createElement("button"); button.className = "btn sm"; button.type = "button";
      button.textContent = d.attached ? "Disconnect" : "Connect";
      button.onclick = async () => {
        button.disabled = true;
        try {
          const result = await api(d.attached ? "/api/usb/detach" : "/api/usb/attach", {
            method: "POST", body: `${d.bus} ${d.address} ${d.product} ${d.vendor ?? 1452}`
          });
          if (!result.ok) toast(result.error || "Couldn't change USB connection.", "bad");
        } catch { toast("Couldn't change USB connection.", "bad"); }
        await refreshUsbDevices();
      };
      row.append(name, button); list.appendChild(row);
    }
  } catch { usbMessage(list, "Couldn't list USB devices."); }
}
$("usb-refresh").onclick = refreshUsbDevices;
$("open-shared").onclick = async () => {
  const r = await api("/api/fs/open", { method: "POST" }).catch(() => ({ ok: false }));
  if (r.ok === false) toast(r.error || "Couldn't open Finder.", "bad");
};
$("export-report").onclick = async () => {
  const r = await api("/api/diagnostics/export", { method: "POST" }).catch(() => ({ ok: false }));
  toast(r.ok ? `Report saved to ${r.path}` : "Couldn't save the report.", r.ok ? "ok" : "bad");
};
$("show-runtime-password").onclick = () => {
  const input = $("runtime-password");
  if (input.type === "text") { input.value = ""; input.type = "password"; $("show-runtime-password").textContent = "Show"; return; }
  if (!window.chrome?.webview) { $("password-message").textContent = "Open WSM Manager to view the runtime password."; return; }
  window.chrome.webview.postMessage("runtime-password:get");
};
$("change-runtime-password").onclick = () => {
  const form = $("password-change-form");
  form.hidden = !form.hidden;
  $("change-runtime-password").setAttribute("aria-expanded", String(!form.hidden));
  if (!form.hidden) $("new-runtime-password").focus();
};
$("save-runtime-password").onclick = () => {
  const value = $("new-runtime-password").value;
  const message = $("password-message");
  if (value !== $("confirm-runtime-password").value) { message.textContent = "Passwords do not match."; return; }
  if (value.length < 8 || value.length > 128 || !/^[\x20-\x7e]+$/.test(value)) {
    message.textContent = "Use 8–128 standard printable characters."; return;
  }
  if (!window.chrome?.webview) { message.textContent = "Open WSM Manager to change the password."; return; }
  $("save-runtime-password").disabled = true; message.textContent = "Changing password.";
  window.chrome.webview.postMessage("runtime-password:set:" + value);
};
$("add-app").onclick = addApp;
$("empty-add").onclick = addApp;


// ---------- Mac desktop mode ----------
// GET/POST /api/desktop (docs/desktop-mode.md). POST fields that are left out reset to their defaults, so every POST
// carries the whole configuration. While the desktop is closed the choices are kept here and sent on the next open.
// A missing endpoint (older daemon) leaves every desktop control disabled.
const SCALE_NOTES = {
  fit: "Fit: scales the whole desktop to fit the window and keeps its shape. Bars appear if the shapes differ.",
  fill: "Fill: covers the whole window and crops the edges if the shapes differ.",
  integer: "Integer: scales by whole numbers only, so pixels stay sharp. Leaves a border around the desktop.",
  native: "1:1: shows each Mac pixel as one screen pixel. A desktop larger than the window is cropped.",
};
const DESK_KEY = "wsm-desktop-config";
const deskCfg = { monitor: null, scale: "fit", borderless: true, modifiers: "windows", capture_keys: true, guest_cursor: false, match_resolution: false, filter: "auto" };
try { Object.assign(deskCfg, JSON.parse(localStorage.getItem(DESK_KEY) || "{}")); } catch {}
const saveDeskCfg = () => { try { localStorage.setItem(DESK_KEY, JSON.stringify(deskCfg)); } catch {} };
let desk = null, deskAvailable = null, hkCapture = null;
const normDesk = (g) => ({ active: !!g.active, monitors: Math.max(1, Number(g.monitors) || 1), monitor: g.monitor, scale: g.scale, fullscreen: !!g.fullscreen,
  keysCaptured: !!g.keys_captured, modifiers: g.modifiers, source: g.source || "", client: g.client || "", gpu: g.gpu || "",
  hotkey: g.hotkey ?? "", hotkeyStatus: g.hotkey_status || "ok", filter: g.filter || "" });
async function deskCall(body) {
  try {
    const r = await fetch(API + "/api/desktop", body ? { method: "POST", body: JSON.stringify(body) } : {});
    if (r.status === 404 || r.status === 405 || r.status === 501) { deskAvailable = false; return null; }
    const j = await r.json().catch(() => ({}));
    deskAvailable = true;
    if (j.error === "restart_required") return { restart_required: true, from: j.from, to: j.to, message: j.message };
    if (j.restarting) return { restarting: true };
    if (!r.ok || j.ok === false) return { error: j.error === "profile_restart_in_progress" ? "macOS is already restarting." : (j.error || "The Mac desktop couldn't be changed.") };
    return normDesk(j.state || j);
  } catch { return null; }        // unreachable: keep the last known state
}
function takeDesk(j) {
  desk = j;
  if (j.active) { deskCfg.scale = j.scale; deskCfg.borderless = j.fullscreen; deskCfg.modifiers = j.modifiers; }
}
async function refreshDesktop() {
  const j = await deskCall();
  if (j && !j.error) takeDesk(j);
  renderDesktop();
}
async function sendDesktop(body, okMsg) {
  let j = await deskCall(body);
  if (j && j.restart_required) {                       // resource profiles: macOS has less than the desktop wants
    const ok = await confirmDialog("Restart macOS with more resources?",
      `Open Mac apps will close. (${profileText(j.from)} → ${profileText(j.to)})`, "Restart and open");
    if (!ok) { await refreshDesktop(); return; }
    j = await deskCall({ ...body, restart_for_profile: true });
  }
  if (j && j.restarting) { trackProfileRestart(); return; }
  if (!j || j.error) { toast((j && j.error) || "The Mac desktop couldn't be changed.", "bad"); await refreshDesktop(); return; }
  takeDesk(j); renderDesktop(); if (okMsg) toast(okMsg);
}
const toggleDesktop = () => sendDesktop(desk && desk.active ? { action: "close" } : { action: "open", ...deskCfg });
// A choice: remember it, and apply it now if the desktop is open.
function chooseDesk(patch) {
  Object.assign(deskCfg, patch); saveDeskCfg();
  if (desk && desk.active) sendDesktop({ action: "open", ...deskCfg }); else renderDesktop();
}
const fmtRes = (s) => (s ? s.replace("x", "×") : "–");
function setSeg(group, value) {
  group.querySelectorAll("button").forEach((b) => { const on = b.dataset.v === value; b.setAttribute("aria-checked", String(on)); b.tabIndex = on ? 0 : -1; });
}
function renderDesktop() {
  const off = deskAvailable === false, on = !!(desk && desk.active);
  const blocked = off || state.runtime === "unreachable" || state.runtime === "not_installed";
  $("open-desktop-label").textContent = on ? "Back to app windows" : "Open Mac desktop";
  $("desk-toggle").textContent = on ? "Back to app windows" : "Open Mac desktop";
  $("open-desktop").disabled = blocked; $("desk-toggle").disabled = blocked;
  $("open-desktop").title = off ? "This version of WSM can't show the Mac desktop." : "";
  $("rt-mode").textContent = on ? "Mac desktop" : "App windows";
  $("desktop-unavailable").hidden = !off;
  const bar = $("desktop-bar");
  if (on) {
    const sig = `${desk.monitor}|${desk.hotkey}`;
    bar.hidden = false;
    if (bar.dataset.sig !== sig) {
      bar.dataset.sig = sig;
      const how = desk.hotkey ? `Press <kbd>${desk.hotkey}</kbd> or choose` : "Choose";
      bar.innerHTML = `<div class="notice" data-tone="ok">${ICON("desktop")}<div><b>Mac desktop is open on monitor ${Number(desk.monitor) + 1}</b>
        Mac apps are shown inside the desktop, not in their own windows. ${how} Back to app windows to leave.
        <div class="actions"><button class="btn sm" id="desk-close" type="button">Back to app windows</button></div></div></div>`;
      $("desk-close").onclick = () => sendDesktop({ action: "close" });
    }
  } else if (!profileJob) { bar.hidden = true; delete bar.dataset.sig; }
  const ctls = ["desk-monitor", "desk-filter", "desk-cursor", "desk-match", "desk-cmd", "desk-capture", "hk-toggle", "hk-off"];
  ctls.forEach((id) => ($(id).disabled = blocked));
  [$("desk-scale"), $("desk-style")].forEach((g) => g.querySelectorAll("button").forEach((b) => (b.disabled = blocked)));
  $("desk-pending").hidden = on || blocked;
  if (!desk) { $("desk-state").textContent = off ? "Not available" : "Checking"; $("desk-detail").textContent = ""; return; }
  $("desk-state").textContent = on ? "Mac desktop is open" : "Mac desktop is closed";
  $("desk-detail").textContent = on ? `${desk.fullscreen ? "Full screen" : "In a window"} on monitor ${Number(desk.monitor) + 1}.` : "Apps open in their own windows.";
  $("desk-guest").textContent = on ? fmtRes(desk.source) : "–";
  $("desk-client").textContent = on ? fmtRes(desk.client) : "–";
  $("desk-keys").textContent = on ? (desk.keysCaptured ? "Sent to the Mac" : "Released to Windows") : "–";
  const sel = $("desk-monitor");
  if (!sel.matches(":focus")) {
    const opts = [["", "Monitor under the pointer"]];
    for (let i = 0; i < desk.monitors; i++) opts.push([String(i), `Monitor ${i + 1}`]);
    sel.replaceChildren(...opts.map(([v, t]) => { const o = document.createElement("option"); o.value = v; o.textContent = t; return o; }));
    sel.value = deskCfg.monitor == null || deskCfg.monitor >= desk.monitors ? "" : String(deskCfg.monitor);
  }
  setSeg($("desk-scale"), deskCfg.scale); $("desk-scale-note").textContent = SCALE_NOTES[deskCfg.scale] || "";
  setSeg($("desk-style"), deskCfg.borderless ? "borderless" : "window");
  setSwitch($("desk-cursor"), deskCfg.guest_cursor); setSwitch($("desk-match"), deskCfg.match_resolution);
  setSwitch($("desk-cmd"), deskCfg.modifiers === "windows"); setSwitch($("desk-capture"), deskCfg.capture_keys);
  if (desk.filter && !$("desk-filter").matches(":focus")) $("desk-filter").value = deskCfg.filter = desk.filter;
  if (!hkCapture) $("hk-toggle-text").textContent = desk.hotkey || "Off";
  $("hk-off").hidden = !desk.hotkey;
  $("hk-status").textContent = desk.hotkeyStatus === "ok" ? "Works from any window." : desk.hotkeyStatus === "off" ? "Turned off." : `The shortcut isn't active: ${desk.hotkeyStatus}`;
}
$("open-desktop").onclick = toggleDesktop;
$("desk-toggle").onclick = toggleDesktop;
$("desk-monitor").onchange = () => chooseDesk({ monitor: $("desk-monitor").value === "" ? null : Number($("desk-monitor").value) });
$("desk-scale").querySelectorAll("button").forEach((b) => (b.onclick = () => chooseDesk({ scale: b.dataset.v })));
$("desk-style").querySelectorAll("button").forEach((b) => (b.onclick = () => chooseDesk({ borderless: b.dataset.v === "borderless" })));
$("desk-filter").onchange = () => chooseDesk({ filter: $("desk-filter").value });
$("desk-cursor").onclick = () => chooseDesk({ guest_cursor: !isOn($("desk-cursor")) });
$("desk-match").onclick = () => chooseDesk({ match_resolution: !isOn($("desk-match")) });
$("desk-cmd").onclick = () => chooseDesk({ modifiers: isOn($("desk-cmd")) ? "mac" : "windows" });
$("desk-capture").onclick = () => chooseDesk({ capture_keys: !isOn($("desk-capture")) });
for (const g of [$("desk-scale"), $("desk-style")]) g.addEventListener("keydown", (e) => {
  const all = [...g.querySelectorAll("button")], i = all.indexOf(document.activeElement);
  const d = e.key === "ArrowRight" || e.key === "ArrowDown" ? 1 : e.key === "ArrowLeft" || e.key === "ArrowUp" ? -1 : 0;
  if (!d || i < 0) return; e.preventDefault(); const n = all[(i + d + all.length) % all.length]; n.click(); n.focus();
});
async function postHotkey(value, okMsg) {
  try {
    const r = await fetch(API + "/api/settings/desktop-hotkey", { method: "POST", body: value });
    const j = await r.json().catch(() => ({}));
    if (!r.ok || j.ok === false) { $("hk-msg-row").hidden = false; $("hk-msg").textContent = j.error || "That shortcut can't be used."; return false; }
    toast(okMsg); return true;
  } catch { toast(NO_SERVICE, "bad"); return false; }
}
// Hotkey capture: press Change, then the new combination. At least one modifier is required.
function captureHotkey() {
  const btn = $("hk-toggle"), text = $("hk-toggle-text"), msg = $("hk-msg"), row = $("hk-msg-row");
  if (hkCapture) return;
  hkCapture = true; btn.textContent = "Cancel"; text.textContent = "Press keys"; row.hidden = false; msg.textContent = "Press the new shortcut, including Ctrl, Alt, Shift or Win. Esc cancels.";
  const done = () => { document.removeEventListener("keydown", onKey, true); hkCapture = null; btn.textContent = "Change"; row.hidden = true; btn.onclick = captureHotkey; renderDesktop(); };
  const onKey = async (e) => {
    e.preventDefault(); e.stopPropagation();
    if (["Control", "Alt", "Shift", "Meta"].includes(e.key)) return;
    if (e.key === "Escape") { done(); return; }
    if (!(e.ctrlKey || e.altKey || e.shiftKey || e.metaKey)) { msg.textContent = "Include Ctrl, Alt, Shift or Win."; return; }
    const key = e.key.length === 1 ? e.key.toUpperCase() : e.key;
    const combo = [e.ctrlKey && "Ctrl", e.altKey && "Alt", e.shiftKey && "Shift", e.metaKey && "Win", key].filter(Boolean).join("+");
    document.removeEventListener("keydown", onKey, true);
    const ok = await postHotkey(combo, `Shortcut set to ${combo}.`);
    if (ok) { hkCapture = null; done(); await refreshDesktop(); } else { document.addEventListener("keydown", onKey, true); text.textContent = "Press keys"; row.hidden = false; }
  };
  document.addEventListener("keydown", onKey, true);
  btn.onclick = done;
}
$("hk-toggle").onclick = captureHotkey;
$("hk-off").onclick = async () => { if (await postHotkey("", "Shortcut turned off.")) await refreshDesktop(); };

// ---------- global shortcuts (Settings) ----------
// GET /api/settings/hotkeys -> {hotkeys:[{action,label,chord,default,status}], conflicts:[{a,b,chord}]}; POST {action, chord} ("" = off, "default" = reset).
let hotkeys = null, hkCapturing = null;
async function refreshHotkeys() {
  try {
    const r = await fetch(API + "/api/settings/hotkeys");
    if (!r.ok) throw 0;
    hotkeys = await r.json(); $("hotkeys-section").hidden = false; renderHotkeys();
  } catch { $("hotkeys-section").hidden = true; }
}
function hkStatusText(h) {
  if (!h.chord) return "Off.";
  return h.status === "ok" ? "Works from any window." : `Not active: ${h.status}`;
}
function renderHotkeys() {
  const g = $("hotkeys-group"); if (!hotkeys || hkCapturing) return;
  g.replaceChildren(...hotkeys.hotkeys.map((h) => {
    const row = document.createElement("div"); row.className = "row"; row.dataset.action = h.action;
    const conflict = hotkeys.conflicts.find((c) => c.a === h.action || c.b === h.action);
    row.innerHTML = `<div><div class="t">${esc(h.label)}</div><div class="d hk-d"></div></div><div class="ctl"><kbd>${esc(h.chord || "Off")}</kbd><button class="btn sm" type="button" data-do="change">Change</button>` +
      `<button class="btn sm subtle" type="button" data-do="off"${h.chord ? "" : " hidden"}>Turn off</button><button class="btn sm subtle" type="button" data-do="reset"${h.chord === h.default ? " hidden" : ""}>Reset</button></div>`;
    row.querySelector(".hk-d").textContent = conflict ? `Same shortcut as another action (${conflict.chord}).` : hkStatusText(h);
    row.querySelector('[data-do="change"]').onclick = () => captureShortcut(row, h);
    row.querySelector('[data-do="off"]').onclick = () => postShortcut(h.action, "", row);
    row.querySelector('[data-do="reset"]').onclick = () => postShortcut(h.action, "default", row);
    return row;
  }));
}
async function postShortcut(action, chord, row) {
  try {
    const r = await fetch(API + "/api/settings/hotkeys", { method: "POST", body: JSON.stringify({ action, chord }) });
    const j = await r.json().catch(() => ({}));
    if (!r.ok || j.ok === false) { const d = row.querySelector(".hk-d"); d.textContent = j.error || "That shortcut can't be used."; d.classList.add("bad"); return false; }
    hotkeys = j; renderHotkeys(); return true;
  } catch { toast(NO_SERVICE, "bad"); return false; }
}
function captureShortcut(row, h) {
  if (hkCapturing) return;
  hkCapturing = true;
  const btn = row.querySelector('[data-do="change"]'), kbd = row.querySelector("kbd"), d = row.querySelector(".hk-d");
  btn.textContent = "Cancel"; kbd.textContent = "Press keys"; d.textContent = "Press the new shortcut, including Ctrl, Alt, Shift or Win. Esc cancels.";
  const done = () => { document.removeEventListener("keydown", onKey, true); hkCapturing = null; renderHotkeys(); };
  const onKey = async (e) => {
    e.preventDefault(); e.stopPropagation();
    if (["Control", "Alt", "Shift", "Meta"].includes(e.key)) return;
    if (e.key === "Escape") { done(); return; }
    if (!(e.ctrlKey || e.altKey || e.shiftKey || e.metaKey)) { d.textContent = "Include Ctrl, Alt, Shift or Win."; return; }
    const key = e.key === " " ? "Space" : e.key.length === 1 ? e.key.toUpperCase() : e.key.replace(/^Arrow/, "");
    const combo = [e.ctrlKey && "Ctrl", e.altKey && "Alt", e.shiftKey && "Shift", e.metaKey && "Win", key].filter(Boolean).join("+");
    document.removeEventListener("keydown", onKey, true);
    hkCapturing = null;
    const ok = await postShortcut(h.action, combo, row);
    if (!ok) { hkCapturing = true; document.addEventListener("keydown", onKey, true); kbd.textContent = "Press keys"; }
  };
  document.addEventListener("keydown", onKey, true);
  btn.onclick = done;
}

// ---------- clipboard helper ----------
async function copyText(text, msg) {
  try { await navigator.clipboard.writeText(text); }
  catch {
    const ta = document.createElement("textarea"); ta.value = text; ta.setAttribute("readonly", ""); ta.style.cssText = "position:fixed;opacity:0";
    document.body.appendChild(ta); ta.select();
    let ok = false; try { ok = document.execCommand("copy"); } catch {}
    ta.remove();
    if (!ok) { toast("Couldn't copy. Select the text and press Ctrl+C.", "bad"); return; }
  }
  toast(msg || "Copied.", "ok");
}

// ---------- network (NAT / LAN address, port forwards, connection test) ----------
// GET /api/net/status, POST /api/net/mode, /api/net/forward, /api/net/forward/remove, /api/net/test. A daemon without them keeps the section hidden.
let net = null;
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
async function refreshNetwork() {
  let n;
  try { n = await api("/api/net/status"); } catch { return; }
  if (!n || n.ok !== true) { net = null; return; }
  net = n; renderNetwork();
}
function renderNetwork() {
  const n = net; if (!n) return;
  $("net-mode").querySelectorAll(".chip").forEach((c) => { const v = c.dataset.v === n.mode; c.setAttribute("aria-checked", String(v)); c.tabIndex = v ? 0 : -1; });
  const bridged = n.mode === "bridged";
  $("net-mode-note").textContent = bridged
    ? "The Mac gets its own address on your network, so phones, other PCs, AirPlay and Bonjour can find it. The private NAT connection stays for WSM itself."
    : "NAT keeps the Mac private behind this PC. It always works and needs no setup. Forward ports below to reach servers in macOS.";
  $("net-bridge-row").hidden = !bridged;
  if (bridged) {
    const sel = $("net-adapter");
    sel.innerHTML = `<option value="">Choose an adapter…</option>` + n.adapters.map((a) => `<option value="${esc(a.id)}"${a.bridge === "no" ? " disabled" : ""}>${esc(a.name)}${(() => { const k = a.kind === "wifi" ? "Wi-Fi" : a.kind === "ethernet" ? "Ethernet" : a.kind; return a.name.toLowerCase().includes(k.toLowerCase()) ? "" : " · " + k; })()}${a.up ? "" : " (not connected)"}${a.ipv4 ? " · " + esc(a.ipv4) : ""}${a.bridge === "no" ? " · can't be used" : ""}</option>`).join("");
    sel.value = n.adapter || "";
    const a = n.adapters.find((x) => x.id === n.adapter);
    $("net-adapter-note").textContent = a ? (a.kind === "wifi" ? "Wi-Fi shares this PC's address for the Mac." : "The Mac appears on the network as its own device.") : "Pick the adapter that is connected to your router.";
    const box = $("net-bridge-notice");
    let title = "", text = "", tone = "warn";
    if (!n.npcap) { title = "Npcap is needed once. "; text = "Bridging uses Npcap, a free packet driver. Run the one-time setup script (docs/networking.md, “Install-NetworkBridge.ps1”) as administrator, then restart macOS. Until then the Mac keeps using NAT."; }
    else if (a && a.note) { title = a.kind === "wifi" ? "Wi-Fi limits. " : "Note. "; text = a.note; }
    else if (n.problem) { title = ""; text = n.problem; }
    box.hidden = !text; box.dataset.tone = tone;
    $("net-bridge-notice-title").textContent = title; $("net-bridge-notice-text").textContent = text;
  }
  $("net-restart-row").hidden = !n.restart_pending;
  // connection facts
  const g = n.guest, lan = g && g.lan && g.lan.ip, nat = g && g.nat && g.nat.ip;
  const fact = (k, v, mono) => `<div><dt>${k}</dt><dd${mono ? ' class="mono"' : ""}>${v ? esc(v) : "–"}</dd></div>`;
  let facts = fact("Mode in use", n.applied ? (n.applied === "bridged" ? "LAN address" : "NAT") : (n.running ? "–" : "macOS is off"));
  facts += fact("Mac address (NAT)", nat || (n.running ? "" : ""), true);
  if (n.applied === "bridged") {
    facts += fact("Mac address (LAN)", lan || (n.bridge && n.bridge.guest_ip), true);
    facts += fact("Hardware address (LAN)", (g && g.lan && g.lan.mac) || n.lan_mac, true);
  }
  facts += fact("Gateway", g && g.gateway, true) + fact("DNS", g && g.dns, true) + fact("Mac name", g && g.hostname && g.hostname + ".local");
  $("net-facts").innerHTML = facts;
  let note = "";
  if (!n.running) note = "macOS isn't running. Addresses show once it starts.";
  else if (n.applied === "bridged" && !lan) note = n.bridge && n.bridge.running ? "Waiting for the router to give the Mac an address…" : "The LAN connection isn't up yet. Check the notes above, or run the connection test.";
  else if (n.applied === "bridged" && n.bridge && n.bridge.running) note = `Bridge running: ${n.bridge.to_wire} frames out, ${n.bridge.to_guest} in.`;
  $("net-conn-note").textContent = note;
  // forwards
  $("net-fwd-list").innerHTML = n.forwards.length ? n.forwards.map((f) =>
    `<li><span class="rule">${f.proto.toUpperCase()} ${f.bind === "0.0.0.0" ? "network" : "this PC"} :${f.host} → Mac :${f.guest}${f.label ? `<small>${esc(f.label)}</small>` : ""}</span><button class="btn sm danger" type="button" data-proto="${f.proto}" data-host="${f.host}" aria-label="Remove forward ${f.proto} ${f.host}">Remove</button></li>`).join("")
    : `<li class="empty">No forwards yet. The built-in SSH forward for WSM (port ${n.ssh_port}) isn't listed.</li>`;
  $("net-fwd-list").querySelectorAll("button[data-host]").forEach((b) => (b.onclick = async () => {
    b.disabled = true;
    const r = await api("/api/net/forward/remove", { method: "POST", body: JSON.stringify({ proto: b.dataset.proto, host: Number(b.dataset.host) }) }).catch(() => ({ ok: false }));
    if (r.ok === false) toast(r.error || "Couldn't remove the forward.", "bad");
    refreshNetwork();
  }));
}
$("net-mode").querySelectorAll(".chip").forEach((c) => (c.onclick = async () => {
  if (!net || c.dataset.v === net.mode) return;
  const body = { mode: c.dataset.v, adapter: net.adapter || "" };
  if (c.dataset.v === "bridged" && !body.adapter) {          // pick the connected adapter that can carry it, if it's obvious
    const ok = net.adapters.filter((a) => a.up && a.bridge !== "no" && a.gateway);
    if (ok.length === 1) body.adapter = ok[0].id;
  }
  if (c.dataset.v === "bridged" && !body.adapter) { net.mode = "bridged"; renderNetwork(); return; }       // show the picker first
  const r = await api("/api/net/mode", { method: "POST", body: JSON.stringify(body) }).catch(() => ({ ok: false }));
  if (r.ok === false) toast(r.error || "Couldn't change the network mode.", "bad");
  else toast(r.restart_pending ? "Saved. Restart macOS to apply." : "Saved. It applies the next time macOS starts.");
  refreshNetwork();
}));
$("net-adapter").onchange = async () => {
  const id = $("net-adapter").value; if (!id) return;
  const r = await api("/api/net/mode", { method: "POST", body: JSON.stringify({ mode: "bridged", adapter: id }) }).catch(() => ({ ok: false }));
  if (r.ok === false) toast(r.error || "Couldn't use that adapter.", "bad");
  else toast(r.restart_pending ? "Saved. Restart macOS to apply." : "Saved. It applies the next time macOS starts.");
  refreshNetwork();
};
$("net-restart").onclick = async () => {
  if (!(await confirmDialog("Restart macOS now?", "Open Mac apps will close. macOS starts again with the new network mode.", "Restart"))) return;
  const s = await api("/api/vm/stop", { method: "POST" }).catch(() => ({ ok: false }));
  if (s.ok) await api("/api/vm/start", { method: "POST" }).catch(() => {});
  else toast(s.error || "Couldn't restart macOS.", "bad");
  refreshRuntime(); refreshNetwork();
};
$("net-fwd-form").onsubmit = async (e) => {
  e.preventDefault();
  const host = Number($("fwd-host").value.trim()), guest = Number($("fwd-guest").value.trim() || $("fwd-host").value.trim());
  const msg = $("fwd-msg");
  if (!(host >= 1 && host <= 65535 && guest >= 1 && guest <= 65535)) { msg.textContent = "Enter ports between 1 and 65535."; $("fwd-host").focus(); return; }
  const b = $("fwd-add"); b.disabled = true; msg.textContent = "";
  const r = await api("/api/net/forward", { method: "POST", body: JSON.stringify({ host, guest, proto: $("fwd-proto").value, bind: $("fwd-bind").value, label: $("fwd-label").value.trim() }) }).catch(() => ({ ok: false, error: NO_SERVICE }));
  b.disabled = false;
  if (r.ok === false) { msg.textContent = r.error || "Couldn't add the forward."; return; }
  msg.textContent = $("fwd-bind").value === "0.0.0.0" ? "Added. Windows may ask to allow QEMU through the firewall; allow it on private networks." : "Added.";
  $("fwd-host").value = $("fwd-guest").value = $("fwd-label").value = "";
  refreshNetwork();
};
$("net-test").onclick = async () => {
  const b = $("net-test"), list = $("net-checks");
  b.disabled = true; b.textContent = "Testing…"; list.innerHTML = "";
  const r = await api("/api/net/test", { method: "POST" }).catch(() => ({ ok: false, error: NO_SERVICE }));
  b.disabled = false; b.textContent = "Test connection";
  if (r.ok !== true) { list.innerHTML = `<li data-ok="false">${ICON("error")}<span>${esc(r.error || "The test couldn't run.")}</span></li>`; return; }
  list.innerHTML = r.checks.map((c) => `<li data-ok="${c.ok}">${ICON(c.ok ? "check" : "error")}<span>${esc(c.label)}${c.ok ? "" : " – failed"}</span></li>`).join("") +
    (r.lan_ip ? `<li data-ok="true">${ICON("info")}<span>LAN address: ${esc(r.lan_ip)}</span></li>` : "");
  if (r.checks.some((c) => !c.ok)) $("net-help").open = true;
};

// ---------- performance ----------
const memHist = [];
const MAX_SAMPLES = 90;                       // about four minutes at one sample per 2.5 s
function spark(values, max) {
  if (values.length < 2) return "";
  const W = 200, H = 36, n = values.length;
  const pts = values.map((v, i) => `${((i / (MAX_SAMPLES - 1)) * W + (W - ((n - 1) / (MAX_SAMPLES - 1)) * W)).toFixed(1)},${(H - 2 - (Math.min(v, max) / max) * (H - 4)).toFixed(1)}`);
  const first = pts[0].split(",")[0], last = pts[n - 1].split(",")[0];
  return `<svg viewBox="0 0 ${W} ${H}" preserveAspectRatio="none" aria-hidden="true"><path class="area" d="M${first},${H} L${pts.join(" L")} L${last},${H}Z"/><path d="M${pts.join(" L")}"/></svg>`;
}
function renderPerf() {
  const vm = state.vm, host = state.host;
  const ram = vm && vm.ram_mb ? vm.ram_mb : 0, used = vm && vm.working_set_mb ? vm.working_set_mb : 0;
  $("perf-mem").textContent = used ? gbText(used) : "–";
  $("perf-mem-sub").textContent = ram ? (used ? `of ${gbText(ram)} allocated (${Math.round((used / ram) * 100)}%)` : `Up to ${gbText(ram)} while apps are open`) : "";
  $("perf-spark").innerHTML = spark(memHist, Math.max(ram, 1));
  $("perf-uptime").textContent = vm && vm.uptime_ms && state.runtime !== "stopped" ? fmtUptime(vm.uptime_ms) : "–";
  $("perf-state").textContent = (RUNTIME_COPY[state.runtime] || {}).label || "";
  $("perf-gpu").textContent = vm && vm.compositor_gpu ? `GPU: ${vm.compositor_gpu}` : "";
  if (host && host.total_ram_mb) {
    const usedH = host.total_ram_mb - (host.avail_ram_mb || 0), pct = Math.round((usedH / host.total_ram_mb) * 100);
    $("perf-host").textContent = gbText(usedH);
    $("perf-host-sub").textContent = `of ${gbText(host.total_ram_mb)} in use (${pct}%)${host.cpu_name ? `. ${host.cpu_name}` : ""}`;
    $("perf-host-meter").style.width = pct + "%"; $("perf-host-track").setAttribute("aria-valuenow", String(pct));
  } else { $("perf-host").textContent = "–"; $("perf-host-sub").textContent = ""; }
}
async function refreshHost() {
  try { const h = await api("/api/system"); if (h && !h.raw && h.ok !== false) state.host = h; } catch {}
  renderPerf();
}

// ---------- files ----------
async function refreshShare() {
  try { const r = await api("/api/share"); if (r && typeof r.enabled === "boolean") setSwitch($("share-toggle"), r.enabled); } catch {}
  refreshFiles();
}
$("share-toggle").onclick = async () => {
  const b = $("share-toggle"), on = !isOn(b); b.disabled = true;
  try { const r = await api("/api/share", { method: "POST", body: on ? "on" : "off" }); if (!r.ok) toast("Couldn't change the setting.", "bad"); }
  catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false; refreshShare();
};
// Mac Files (wsmfs). The daemon has no endpoint for it yet; when GET /api/files/status exists the buttons light up.
// Contract: docs/feature-roadmap-ui.md.
async function refreshFiles() {
  let s = null;
  try { const r = await fetch(API + "/api/files/status"); if (r.ok) s = await r.json(); } catch {}
  const live = !!(s && typeof s.running === "boolean");
  $("files-soon").hidden = live;
  ["files-open", "files-start", "files-stop"].forEach((id) => ($(id).disabled = !live));
  if (live) {
    const c = s.counters && typeof s.counters === "object" ? s.counters : null;
    $("files-state").textContent = s.installed === false ? "wsmfs.exe isn't installed next to WSM."
      : s.running ? "Running. The WSM Mac folder is available in File Explorer." + (c && c.reads != null ? ` ${c.reads} reads so far.` : "")
      : s.mac_running ? "Stopped. The WSM Mac folder is empty until it starts." : "Stopped. Start macOS first, then start the file provider.";
    $("files-start").disabled = s.running || s.installed === false || s.mac_running === false; $("files-stop").disabled = !s.running;
    if (s.path) $("files-path").textContent = s.path;
  }
}
const filesCall = (action, msg) => async () => {
  const r = await api("/api/files/" + action, { method: "POST" }).catch(() => ({ ok: false }));
  toast(r.ok ? msg : r.error || "That didn't work.", r.ok ? "ok" : "bad"); refreshFiles();
};
$("files-open").onclick = filesCall("open", "Opening the WSM Mac folder.");
$("files-start").onclick = filesCall("start", "Starting the file provider.");
$("files-stop").onclick = filesCall("stop", "Stopped the file provider.");
$("files-copy").onclick = () => copyText($("files-path").textContent, "Path copied.");

// ---------- developer ----------
// GET /api/dev/status {mac:"running"|"off", refreshing, checked_ms_ago, report:{xcode,clt,simulators,identities}}; POST /api/dev/refresh. Read-only; the daemon never
// starts macOS for it, so with the Mac off the page shows the last report (if any) and says so. POST /api/terminal/open opens Windows Terminal.
function agoText(ms) {
  if (ms == null || ms < 0) return "never";
  const s = Math.round(ms / 1000);
  if (s < 5) return "just now";
  if (s < 60) return `${s} s ago`;
  const m = Math.round(s / 60);
  if (m < 60) return `${m} min ago`;
  return `${Math.round(m / 60)} h ago`;
}
let devData = null, devTimer = 0;
// ---------- Running on the Mac (docs/mac-apps-mirroring.md) ----------
let runningPoll = 0;
const el = (tag, cls, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text !== undefined) e.textContent = text; return e; };
const plural = (n, one, many) => `${n} ${n === 1 ? one : many}`;
function runningCount(r) {
  const n = r && r.known ? (r.apps || []).filter((a) => a.policy !== "prohibited").length : 0;
  const c = $("running-count");
  c.hidden = !n; c.textContent = n ? String(n) : "";
}
async function refreshRunningCount() {
  if (currentView === "running") return;
  try { runningCount(await api("/api/mac/apps")); } catch {}
}
function appRow(a) {
  const row = el("div", "row");
  const info = el("div");
  const t = el("div", "t", a.name || a.bundle);
  if (a.badge) { const b = el("span", "tag badge num", a.badge); b.title = "Badge on its Dock icon"; t.append(b); }
  if (a.active) t.append(el("span", "tag ok", "In front"));
  if (a.hidden) t.append(el("span", "tag quiet", "Hidden"));
  info.append(t);
  let where;
  if (a.windows_on_host > 0) where = `${plural(a.windows_on_host, "window", "windows")} on Windows`;
  else if (a.policy === "accessory") where = "In the Mac menu bar";
  else if (a.mac_windows === 0) where = "No windows open";
  else if (a.mac_windows > 0) where = `${plural(a.mac_windows, "window", "windows")} on the Mac`;
  else where = "";
  info.append(el("div", "d", where));
  const ctl = el("div", "ctl");
  const btn = (label, verb, cls = "btn sm") => { const b = el("button", cls, label); b.type = "button"; b.onclick = () => macAppAction(verb, a, b); return b; };
  ctl.append(btn("Show", "activate"));
  if (a.policy === "regular" && !a.hidden) ctl.append(btn("Hide", "hide"));
  if (a.can_quit) ctl.append(btn("Quit", "quit", "btn sm danger"));
  row.append(info, ctl);
  return row;
}
async function refreshRunning() {
  clearTimeout(runningPoll);
  let r;
  try { r = await api("/api/mac/apps"); } catch { $("running-note").textContent = NO_SERVICE; return; }
  const list = $("running-list"), note = $("running-note");
  runningCount(r);
  const apps = r && Array.isArray(r.apps) ? r.apps : [];
  list.replaceChildren();
  if (!r || r.known === undefined) { note.textContent = "Not available in this version of WSM."; list.hidden = true; return; }
  if (!r.known) { note.textContent = "macOS isn't running, or WSM hasn't heard from it yet. Apps appear here a few seconds after macOS starts."; list.hidden = true; }
  else if (!apps.length) { note.textContent = "No apps are open on the Mac."; list.hidden = true; }
  else {
    note.textContent = "";
    list.hidden = false;
    const shown = apps.filter((a) => a.policy !== "prohibited"), helpers = apps.filter((a) => a.policy === "prohibited");
    shown.forEach((a) => list.append(appRow(a)));
    if (helpers.length) {
      const row = el("div", "row"), info = el("div");
      info.append(el("div", "t", plural(helpers.length, "background helper", "background helpers")),
                  el("div", "d", helpers.map((a) => a.name || a.bundle).join(", ")));
      row.append(info, el("div"));
      list.append(row);
    }
  }
  refreshCompanionLog();
  if (currentView === "running") runningPoll = setTimeout(refreshRunning, 3000);
}
async function macAppAction(verb, a, button) {
  if (verb === "quit" && !(await confirmDialog(`Quit ${a.name || a.bundle}?`, "The app may ask to save changes first, on the Mac.", "Quit"))) return;
  if (button) button.disabled = true;
  const r = await api(`/api/mac/apps/${verb}`, { method: "POST", body: JSON.stringify({ bundle: a.bundle }) }).catch(() => ({ ok: false, error: "" }));
  if (!r.ok) {
    const why = { "mac not connected": "macOS isn't running.", "not running": `${a.name} isn't running any more.`, protected: `WSM doesn't quit ${a.name}: macOS needs it.` }[r.error];
    toast(why || "That didn't work. Try again in a moment.", "bad");
  }
  setTimeout(refreshRunning, 600);
}
$("running-sync").onclick = async () => {
  await api("/api/mac/apps/sync", { method: "POST" }).catch(() => {});
  setTimeout(refreshRunning, 800);
};

// WSM Companion: what the Mac asked for (no targets are kept, docs/companion.md).
const COMPANION_KIND = { app: "Open a Windows app", window: "Show a Windows window", file: "Open a file", folder: "Open a folder", url: "Open a link" };
async function refreshCompanionLog() {
  let r;
  try { r = await api("/api/companion/log"); } catch { return; }
  const ul = $("companion-log");
  ul.replaceChildren();
  const off = !r || !Array.isArray(r.log);
  $("companion-push").disabled = off;
  if (off) { ul.append(el("li", "", r && r.error === "companion off" ? "WSM Companion is turned off on this PC." : "Not available in this version of WSM.")); return; }
  const log = r.log.slice(-8).reverse(), now = typeof r.now_ms === "number" ? r.now_ms : null;
  if (!log.length) { ul.append(el("li", "", "Nothing yet.")); return; }
  for (const e of log) {
    const li = el("li");
    li.append(el("span", "when", now !== null ? agoText(Math.max(0, now - e.at)) : ""),
              el("span", "", COMPANION_KIND[e.kind] || "Request"),
              el("span", e.outcome === "allowed" ? "ok" : "no", e.outcome === "allowed" ? "Done" : `Refused: ${e.outcome}`));
    ul.append(li);
  }
}
$("companion-push").onclick = async () => {
  const r = await api("/api/companion/push", { method: "POST" }).catch(() => ({ ok: false }));
  toast(r.ok ? "Sent to the Mac." : "macOS isn't running.", r.ok ? "" : "bad");
};

// ---------- WSM tools in macOS: the guest payload (docs/guest-bundle.md) ----------
let guestPoll = 0, guestState = null;
async function refreshGuest() {
  clearTimeout(guestPoll);
  let g;
  try { g = await api("/api/guest/status"); } catch { return; }
  const note = $("guest-note"), check = $("guest-check"), upd = $("guest-update"), re = $("guest-reinstall");
  if (!g || g.host_version === undefined) { note.textContent = "Not available in this version of WSM."; check.disabled = true; upd.hidden = re.hidden = true; return; }
  guestState = g;
  const gi = g.guest || {}, b = g.bundle;
  $("guest-version").textContent = gi.installed ? gi.version : "";
  let text;
  if (g.busy) text = "Working in macOS. Installing can take a few minutes.";
  else switch (g.action) {
    case "none": text = "Up to date." + (g.checked_ms ? ` Checked ${new Date(g.checked_ms).toLocaleString()}.` : ""); break;
    case "install": text = gi.installed ? `Version ${b ? b.version : ""} is ready to install.` : "Not installed in macOS yet."; break;
    case "guest_unreachable": text = "macOS isn't running. WSM checks when it starts."; break;
    case "host_too_old": text = `These tools need WSM ${b ? b.min_host_version : ""} or later.`; break;
    case "no_bundle": text = "This copy of WSM has no macOS tools to install."; break;
    default: text = g.reason === "not checked yet" || !g.reason ? "Not checked yet." : g.reason;
  }
  if (!g.busy && g.last && g.last.ran && g.last.exit_code !== 0) text += ` The last install didn't finish: ${g.last.message || "error " + g.last.exit_code}.`;
  note.textContent = text;
  check.disabled = !!g.busy;
  check.textContent = g.busy ? "Working" : "Check now";
  upd.hidden = g.busy || g.action !== "install";
  upd.textContent = gi.installed ? "Update" : "Install";
  re.hidden = g.busy || g.action !== "none" || !gi.installed;
  if (g.busy && isSettingsOpen()) guestPoll = setTimeout(refreshGuest, 1500);
}
async function guestJob(path, body) {
  const r = await api(path, { method: "POST", body: body ? JSON.stringify(body) : "" }).catch(() => ({ ok: false }));
  if (!r.ok) toast(r.error === "busy" ? "WSM is already working on it." : "That didn't start. Try again in a moment.", "bad");
  refreshGuest();
}
$("guest-check").onclick = () => guestJob("/api/guest/check");
$("guest-update").onclick = () => guestJob("/api/guest/update", {});
$("guest-reinstall").onclick = async () => {
  if (!(await confirmDialog("Reinstall WSM's tools in macOS?", "Mac apps keep running. The tools are rebuilt in macOS, which can take a few minutes.", "Reinstall"))) return;
  guestJob("/api/guest/update", { force: true });
};

async function refreshDev() {
  let r; try { r = await api("/api/dev/status"); } catch { r = null; }
  if (!r || !r.mac) { devData = null; $("dev-note").textContent = "Not available in this version of WSM."; $("dev-refresh").disabled = true; return; }
  devData = r; renderDev();
  clearTimeout(devTimer);
  if (currentView === "developer" && (r.refreshing || (r.mac === "running" && !r.report))) devTimer = setTimeout(refreshDev, 2000);
}
function renderDev() {
  const r = devData; if (!r) return;
  const off = r.mac !== "running", rep = r.report;
  $("dev-refresh").disabled = off || !!r.refreshing;
  $("dev-refresh").textContent = r.refreshing ? "Checking..." : "Check now";
  $("dev-note").textContent = off ? (rep ? `Mac is off. Showing the last check (${agoText(r.checked_ms_ago)}).` : "Mac is off. Start macOS to check; WSM does not start it for this.")
    : r.refreshing ? "Checking inside macOS..." : rep ? `Checked ${agoText(r.checked_ms_ago)}. Nothing here changes macOS.` : "Waiting for the first check...";
  const dash = off && !rep ? "Mac is off" : "–";
  if (!rep) { for (const id of ["dev-xcode", "dev-clt", "dev-sims", "dev-ids"]) $(id).textContent = dash; return; }
  $("dev-xcode").textContent = rep.xcode.installed ? `Xcode ${rep.xcode.version}${rep.xcode.build ? " (" + rep.xcode.build + ")" : ""} at ${rep.xcode.path}` : "Not installed";
  $("dev-clt").textContent = rep.clt.installed ? `Installed, version ${rep.clt.version}` : "Not installed";
  const booted = rep.simulators.filter((x) => x.state === "Booted").length;
  $("dev-sims").textContent = rep.simulators.length ? `${rep.simulators.length} available${booted ? `, ${booted} running` : ""}: ` + rep.simulators.slice(0, 6).map((x) => `${x.name} (${x.runtime})`).join(", ") + (rep.simulators.length > 6 ? ", ..." : "")
    : rep.xcode.installed ? "None available" : "Needs Xcode";
  $("dev-ids").textContent = rep.identities.length ? rep.identities.map((x) => x.name).join("; ") : "None";
}
$("dev-refresh").onclick = async () => {
  const r = await api("/api/dev/refresh", { method: "POST" }).catch(() => ({ ok: false }));
  if (r.ok === false) toast(r.error || "That didn't work.", "bad");
  refreshDev();
};
async function openTerminal() {
  const r = await api("/api/terminal/open", { method: "POST" }).catch(() => ({ ok: false }));
  toast(r.ok ? "Opening a terminal in macOS." : r.error || "Couldn't open a terminal.", r.ok ? "ok" : "bad");
}
$("ssh-open").onclick = openTerminal;

// ---------- AI agents (docs/agents.md) ----------
// GET/POST /api/agent/settings {policy, permissions:[{key,title,detail,on,default}], mcp_command, terminal, terminal_off};
// GET /api/agent/activity?n=N {items:[{t,via,tool,summary,ok,ms,client}]}; POST /api/agent/terminal {action}.
let agentData = null;
async function refreshAgents() {
  let r; try { r = await api("/api/agent/settings"); } catch { r = null; }
  if (!r || !r.ok) { $("agent-perms").replaceChildren(); $("agent-log-note").textContent = "Not available in this version of WSM."; return; }
  agentData = r;
  $("agent-cmd").textContent = r.mcp_command;
  const installed = r.terminal === "current" || r.terminal === "stale";
  $("term-toggle").textContent = installed ? "Remove from Windows Terminal" : "Add to Windows Terminal";
  $("term-toggle").dataset.action = installed ? "remove" : "install";
  const list = $("agent-perms");
  list.replaceChildren();
  const all = r.permissions || [];
  const master = all.find((p) => p.key === "mcp");
  for (const p of all) {
    const row = el("div", "row");
    const info = el("div");
    const t = el("div", "t", p.title); t.id = `l-agent-${p.key}`;
    info.append(t, el("div", "d", p.detail));
    const sw = el("div", "sw");
    const st = el("span", "state", p.on ? "On" : "Off"); st.setAttribute("aria-hidden", "true");
    const b = el("button", "switch"); b.type = "button"; b.setAttribute("role", "switch");
    b.setAttribute("aria-checked", String(!!p.on)); b.setAttribute("aria-labelledby", t.id);
    if (p.key !== "mcp" && master && !master.on) { b.disabled = true; row.classList.add("dim"); }
    b.onclick = async () => {
      b.disabled = true;
      const res = await api("/api/agent/settings", { method: "POST", body: JSON.stringify({ [p.key]: !p.on }) }).catch(() => ({ ok: false }));
      if (!res.ok) toast(res.error || "That didn't save.", "bad");
      refreshAgents();
    };
    sw.append(st, b);
    row.append(info, sw);
    list.append(row);
  }
  refreshAgentLog();
}
async function refreshAgentLog() {
  let r; try { r = await api("/api/agent/activity?n=30"); } catch { r = null; }
  const box = $("agent-log");
  box.replaceChildren();
  if (!r || !r.ok) { $("agent-log-note").textContent = "Couldn't read the activity log."; return; }
  const items = r.items || [];
  $("agent-log-note").textContent = items.length ? `The last ${plural(items.length, "action", "actions")}, newest first. Typed text is never recorded.` : "Nothing yet. Agents' actions show up here.";
  for (const a of items) {
    const row = el("div", "row");
    const info = el("div");
    const t = el("div", "t", a.summary || a.tool);
    if (!a.ok) t.append(el("span", "tag bad", "Failed"));
    const who = a.via === "mcp" ? (a.client ? `Agent (${a.client})` : "Agent") : "Command line";
    info.append(t, el("div", "d", `${who} · ${a.tool} · ${agoText(Date.now() - a.t)}${a.ms >= 1000 ? ` · ${(a.ms / 1000).toFixed(1)} s` : ""}`));
    row.append(info);
    box.append(row);
  }
}
$("agent-copy").onclick = () => copyText($("agent-cmd").textContent, "Command copied. Paste it in a terminal.");
$("agent-log-refresh").onclick = refreshAgentLog;
$("term-toggle").onclick = async () => {
  const action = $("term-toggle").dataset.action || "install";
  const r = await api("/api/agent/terminal", { method: "POST", body: JSON.stringify({ action }) }).catch(() => ({ ok: false }));
  toast(r.ok ? (action === "install" ? "Added. Open a new tab in Windows Terminal and pick macOS." : "Removed from Windows Terminal.") : r.error || "That didn't work.", r.ok ? "ok" : "bad");
  refreshAgents();
};
async function refreshClipboard() {
  let r; try { r = await api("/api/clipboard"); } catch { r = null; }
  if (!r || r.shared === undefined) return;
  const parts = [];
  if (r.to_mac_ms_ago >= 0) parts.push(`Windows to Mac ${agoText(r.to_mac_ms_ago)}`);
  if (r.from_mac_ms_ago >= 0) parts.push(`Mac to Windows ${agoText(r.from_mac_ms_ago)}`);
  $("clip-note").textContent = parts.length ? "Last copied across: " + parts.join(", ") + "." : "Text, pictures and formatted text you copy in Windows or in a Mac app are available in the other. Nothing has crossed yet this session.";
  $("clip-state").textContent = r.mac === "running" ? "On" : "Mac is off";
  $("clip-state").className = "tag " + (r.mac === "running" ? "ok" : "soon");
}
$("ssh-copy").onclick = () => copyText($("ssh-cmd").textContent, "Command copied.");

// ---------- diagnostics ----------
async function bugReportText() {
  const [upd, res, idle] = await Promise.all([api("/api/update/status").catch(() => ({})), api("/api/settings/resources").catch(() => ({})), api("/api/settings/idle-shutdown").catch(() => ({}))]);
  await refreshHost(); await refreshDesktop();
  const vm = state.vm || {}, h = state.host || {}, d = desk || {};
  const os = (navigator.userAgent.match(/Windows NT [\d.]+/) || ["Windows"])[0];
  const lines = [
    `WSM ${upd.current || "unknown"}${upd.available ? ` (update ${upd.latest} available)` : ""}`,
    `${os}; ${h.cpu_name || "CPU unknown"}; ${h.logical_cpus || "?"} logical cores; ${h.total_ram_mb ? gbText(h.total_ram_mb) : "?"} RAM`,
    `Runtime: ${state.runtime}; ${vm.vcpus || "?"} cores, ${vm.ram_mb ? gbText(vm.ram_mb) : "?"} allocated, ${vm.working_set_mb ? gbText(vm.working_set_mb) : "?"} in use; up ${vm.uptime_ms ? fmtUptime(vm.uptime_ms) : "n/a"}`,
    `GPU: ${vm.compositor_gpu || h.gpu || "unknown"}`,
    `Open apps: ${state.running.size}; idle shutdown: ${idle.enabled ? "on" : "off"}`,
    `Desktop mode: ${deskAvailable === false ? "not in this build" : d.active ? `open (${d.scale}, ${fmtRes(d.source)})` : "closed"}${d.hotkey ? `; hotkey ${d.hotkey}` : ""}`,
    `Setup: ${state.setup && state.setup.state ? state.setup.state : "n/a"}${vm.last_error ? `; last error: ${vm.last_error}` : ""}`,
  ];
  return lines.join("\n");
}
$("copy-report").onclick = async () => { const b = $("copy-report"); b.disabled = true; try { await copyText(await bugReportText(), "Bug report details copied."); } finally { b.disabled = false; } };

// ---------- command palette (Ctrl+K) ----------
let palItems = [], palSel = 0;
function paletteSource() {
  const items = [];
  const pages = [["library", "Apps"], ["desktop", "Mac desktop"], ["running", "Running on the Mac"], ["files", "Files"], ["developer", "Developer"], ["snapshots", "Snapshots"], ["performance", "Performance"], ["network", "Network"], ["settings", "Settings"]];
  pages.forEach(([v, l]) => items.push({ label: `Go to ${l}`, hint: "Page", run: () => showView(v) }));
  items.push({ label: desk && desk.active ? "Back to app windows" : "Open Mac desktop", hint: "Action", run: toggleDesktop });
  if (sess && sessAvail !== false) items.push({ label: ["active", "login_screen", "signing_in"].includes(sess.state) ? "Show macOS full session" : "Start macOS full session", hint: "Action", run: () => { showView("desktop"); sessPrimary(); } });
  items.push({ label: "Install app", hint: "Action", run: addApp });
  items.push({ label: AWAKE.includes(state.runtime) ? "Sleep macOS" : "Wake macOS", hint: "Action", run: () => $("rt-toggle").click() });
  items.push({ label: "Shut down macOS", hint: "Action", run: () => $("rt-stop").click() });
  items.push({ label: "Check for updates", hint: "Action", run: async () => { await api("/api/update/check", { method: "POST" }).catch(() => {}); showView("settings"); } });
  items.push({ label: "Test network connection", hint: "Action", run: () => { showView("network"); setTimeout(() => $("net-test").click(), 50); } });
  items.push({ label: "Add a port forward", hint: "Action", run: () => { showView("network"); setTimeout(() => $("fwd-host").focus(), 50); } });
  items.push({ label: "Copy SSH command", hint: "Action", run: () => copyText($("ssh-cmd").textContent, "Command copied.") });
  items.push({ label: "Copy bug report details", hint: "Action", run: () => $("copy-report").click() });
  items.push({ label: "Save logs", hint: "Action", run: () => $("export-report").click() });
  items.push({ label: "Open Mac files folder", hint: "Action", run: () => { showView("files"); $("files-open").click(); } });
  items.push({ label: "Open Windows Terminal (ssh wsm)", hint: "Action", run: openTerminal });
  items.push({ label: "Check developer tools", hint: "Action", run: () => { showView("developer"); setTimeout(() => $("dev-refresh").click(), 50); } });
  items.push({ label: "Start Mac file provider", hint: "Action", run: () => { showView("files"); setTimeout(() => $("files-start").click(), 50); } });
  items.push({ label: "Stop Mac file provider", hint: "Action", run: () => { showView("files"); setTimeout(() => $("files-stop").click(), 50); } });
  items.push({ label: "Copy Mac Files path", hint: "Action", run: () => copyText($("files-path").textContent, "Path copied.") });
  state.apps.forEach((a) => items.push({ label: `Open ${a.name}`, hint: "App", run: () => openApp(a) }));
  return items;
}
function renderPalette() {
  const q = $("pal-input").value.trim().toLowerCase().split(/\s+/).filter(Boolean);
  palItems = paletteSource().filter((it) => q.every((t) => it.label.toLowerCase().includes(t))).slice(0, 40);
  palSel = Math.min(palSel, Math.max(0, palItems.length - 1));
  const list = $("pal-list");
  list.replaceChildren(...(palItems.length ? palItems.map((it, i) => {
    const li = document.createElement("li"); li.id = "pal-" + i; li.setAttribute("role", "option"); li.setAttribute("aria-selected", String(i === palSel));
    li.innerHTML = `<span></span><span class="hint"></span>`; li.firstChild.textContent = it.label; li.lastChild.textContent = it.hint;
    li.onclick = () => runPalette(i); li.onmousemove = () => { if (palSel !== i) { palSel = i; renderPalette(); } };
    return li;
  }) : [Object.assign(document.createElement("li"), { className: "none", textContent: "Nothing matches." })]));
  $("pal-input").setAttribute("aria-activedescendant", palItems.length ? "pal-" + palSel : "");
  list.querySelector('[aria-selected="true"]')?.scrollIntoView({ block: "nearest" });
}
function openPalette() { if ($("palette").open) return; hideMenu(); $("pal-input").value = ""; palSel = 0; $("palette").showModal(); renderPalette(); $("pal-input").focus(); }
function runPalette(i) { const it = palItems[i]; if (!it) return; $("palette").close(); setTimeout(() => it.run(), 0); }
$("open-palette").onclick = openPalette;
$("pal-input").oninput = () => { palSel = 0; renderPalette(); };
$("pal-input").addEventListener("keydown", (e) => {
  if (e.key === "ArrowDown") { palSel = Math.min(palSel + 1, palItems.length - 1); renderPalette(); e.preventDefault(); }
  else if (e.key === "ArrowUp") { palSel = Math.max(palSel - 1, 0); renderPalette(); e.preventDefault(); }
  else if (e.key === "Enter") { runPalette(palSel); e.preventDefault(); }
});
document.addEventListener("keydown", (e) => {
  if ((e.ctrlKey || e.metaKey) && !e.shiftKey && !e.altKey && e.key.toLowerCase() === "k") { e.preventDefault(); if ($("palette").open) $("palette").close(); else openPalette(); }
});

// ---------- toast ----------
let toastTimer;
function toast(msg, tone = "") {
  const t = $("toast");
  t.hidden = true; void t.offsetWidth;          // restart the entrance animation
  t.textContent = msg; t.dataset.tone = tone; t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (t.hidden = true), tone === "bad" ? 7000 : 4200);
}

// ---------- macOS full session (docs/full-session.md) ----------
// GET /api/session, POST /api/session/{start,stop,show,settings,shortcut}. A daemon without them keeps the section hidden.
// The password never travels through the HTTP API: "Reveal" asks WSM's own window (WebView2 message) to read it.
let sess = null, sessAvail = null, sessSettingsBusy = false, sessPwTimer = null;
const SESS_BUSY_TEXT = {
  starting_vm: "Starting macOS", preparing_account: "Preparing the account", leaving_rootless: "Closing the app-window session",
  signing_in: "Signing in", stopping: "Signing out", returning_rootless: "Going back to app windows",
};
const SESS_RESERVED = ["wsm", "root", "admin", "daemon", "nobody", "guest", "shared", "sudo", "staff", "wheel", "system", "operator", "ftp", "mail", "www", "sshd", "wsmd"];
function sessAccountProblem(v) {
  if (!/^[a-z][a-z0-9_]{0,30}$/.test(v)) return "Use 1 to 31 lowercase letters, digits or _, starting with a letter.";
  if (SESS_RESERVED.includes(v)) return v === "wsm" ? "wsm is the app-window account. Pick another name." : "That name is reserved by macOS.";
  return "";
}
async function sessCall(path, body) {
  try {
    const r = await fetch(API + path, body === undefined ? {} : { method: "POST", body: JSON.stringify(body) });
    if (r.status === 404 || r.status === 405 || r.status === 501) { sessAvail = false; return null; }
    const j = await r.json().catch(() => ({}));
    sessAvail = true;
    if (j.error === "restart_required") return { restart_required: true, from: j.from, to: j.to, message: j.message };
    if (!r.ok || j.ok === false) return { error: j.error || "That didn't work." };
    return j;
  } catch { return null; }
}
async function refreshSession() {
  const j = await sessCall("/api/session");
  if (j && typeof j.state === "string") sess = j;        // (a failed session carries its own "error" text)
  renderSession();
}
function renderSession() {
  const off = sessAvail === false;
  $("session-group").hidden = off || !sess; $("g-session").hidden = off || !sess;
  $("open-session").hidden = off || !sess;
  if (off || !sess) return;
  const st = sess.state, S = sess.settings || {};
  const busy = !!sess.busy, active = st === "active", login = st === "login_screen", running = active || login || st === "signing_in";
  const unreachable = state.runtime === "unreachable" || state.runtime === "not_installed";
  const title = busy ? `${SESS_BUSY_TEXT[st] || "Working"}…` : active ? "Full session is running" : login ? "Waiting at the macOS login window" : st === "failed" ? "Full session didn't start" : "Full session is off";
  $("session-state-title").textContent = title;
  $("session-state-note").textContent = busy ? "This takes a short while. Keep this window open or close it; WSM carries on."
    : active ? (sess.desktop_open ? "The whole Mac is open on your screen. Press Ctrl+Alt+M to hide the picture; the session keeps running." : "Signed in, but its screen is closed. Choose Show screen.")
    : login ? (S.sign_in === "auto" ? (sess.note || "Automatic sign-in is taking longer than usual.") : `Sign in as ${S.account} with the password below.`)
    : "The whole Mac with its own account: login window, Dock, menu bar and every app on one screen. App windows are not used while it runs.";
  const start = $("session-start"), stop = $("session-stop");
  start.hidden = running && !!sess.desktop_open;
  start.textContent = running ? "Show screen" : "Start full session";
  start.disabled = busy || unreachable;
  stop.hidden = !running; stop.disabled = busy;
  const label = $("open-session-label");
  label.textContent = running ? (sess.desktop_open ? "Full session" : "Show full session") : "macOS full session";
  $("open-session").disabled = busy || unreachable;
  const er = $("session-error-row");
  er.hidden = st !== "failed" || !sess.error;
  if (!er.hidden) $("session-error").textContent = sess.error;
  const locked = busy || running;                                     // the account can't change while it is in use
  if (!sessSettingsBusy) {
    if (document.activeElement !== $("session-account")) $("session-account").value = S.account || "";
    $("session-signin").value = S.sign_in || "login_window";
    setSwitch($("session-admin"), !!S.admin); setSwitch($("session-region"), !!S.match_windows_region);
    setSwitch($("session-tz"), !!S.set_time_zone); setSwitch($("session-force"), !!S.force_logout);
    setSwitch($("session-lnk"), !!sess.shortcut);
  }
  $("session-account").disabled = locked; $("session-admin").disabled = locked; $("session-signin").disabled = busy;
  $("session-pw-show").disabled = !sess.password_saved;
  $("session-pw-note").textContent = sess.password_saved
    ? "WSM made a strong random password and keeps it on this PC, protected by Windows. It is only shown when you choose Reveal."
    : "WSM creates a strong random password the first time you start the session. You never have to pick one.";
}
async function sessSave(patch, okMsg) {
  sessSettingsBusy = true;
  const j = await sessCall("/api/session/settings", patch);
  sessSettingsBusy = false;
  if (!j || j.error) toast((j && j.error) || "Couldn't save that.", "bad"); else if (okMsg) toast(okMsg);
  await refreshSession();
}
async function sessStart(restart) {
  const j = await sessCall("/api/session/start", restart ? { restart_for_profile: true } : {});
  if (j && j.restart_required) {
    const ok = await confirmDialog("Restart macOS with more resources?", `Open Mac apps will close. (${profileText(j.from)} → ${profileText(j.to)})`, "Restart and start");
    if (ok) return sessStart(true);
    return;
  }
  if (!j || j.error) toast((j && j.error) || "The full session couldn't start.", "bad");
  await refreshSession();
}
async function sessPrimary() {
  if (!sess) return;
  if (["active", "login_screen", "signing_in"].includes(sess.state)) {
    const j = await sessCall("/api/session/show", {});
    if (!j || j.error) toast((j && j.error) || "The screen couldn't be opened.", "bad");
    return refreshSession();
  }
  await sessStart(false);
}
$("session-start").onclick = sessPrimary;
$("open-session").onclick = sessPrimary;
$("session-stop").onclick = async () => {
  if (!(await confirmDialog("Sign out of the full session?", "Apps in the full session close. App windows come back.", "Sign out"))) return;
  const j = await sessCall("/api/session/stop", {});
  if (!j || j.error) toast((j && j.error) || "It couldn't be stopped.", "bad");
  await refreshSession();
};
$("session-signin").onchange = () => sessSave({ sign_in: $("session-signin").value });
const sessAccountCommit = async () => {
  const v = $("session-account").value.trim().toLowerCase();
  const msg = $("session-account-msg"), row = $("session-account-msg-row");
  const problem = sessAccountProblem(v);
  row.hidden = !problem; msg.textContent = problem;
  if (problem || !sess || v === (sess.settings || {}).account) return;
  await sessSave({ account: v }, "Account name saved.");
};
$("session-account").onchange = sessAccountCommit;
$("session-account").onkeydown = (e) => { if (e.key === "Enter") sessAccountCommit(); };
[["session-admin", "admin"], ["session-region", "match_windows_region"], ["session-tz", "set_time_zone"], ["session-force", "force_logout"]].forEach(([id, key]) => {
  $(id).onclick = () => { const b = $(id); const on = !isOn(b); setSwitch(b, on); sessSave({ [key]: on }); };
});
$("session-lnk").onclick = async () => {
  const b = $("session-lnk"); const on = !isOn(b); setSwitch(b, on);
  await sessCall("/api/session/shortcut", on); await refreshSession();
};
function sessHidePassword() {
  clearTimeout(sessPwTimer);
  $("session-pw").textContent = ""; $("session-pw-copy").hidden = true; $("session-pw-show").textContent = "Reveal";
}
$("session-pw-show").onclick = () => {
  if ($("session-pw").textContent) { sessHidePassword(); return; }
  if (!window.chrome?.webview) { toast("Open WSM Manager to reveal the password.", "bad"); return; }
  window.chrome.webview.postMessage("full-session-password:get");
};
$("session-pw-copy").onclick = async () => {
  try { await navigator.clipboard.writeText($("session-pw").textContent); toast("Password copied."); } catch { toast("Couldn't copy. Select the password and copy it.", "bad"); }
};
window.chrome?.webview?.addEventListener("message", (e) => {
  if (e.data?.type !== "fullSessionPassword") return;
  if (!e.data.ok) { toast(e.data.message || "The password isn't available.", "bad"); return; }
  $("session-pw").textContent = e.data.password; $("session-pw-copy").hidden = false; $("session-pw-show").textContent = "Hide";
  clearTimeout(sessPwTimer); sessPwTimer = setTimeout(sessHidePassword, 30000);       // never left on screen
});

// ---------- polling ----------
async function refreshApps() {
  try { const a = await api("/api/apps"); state.apps = Array.isArray(a) ? a : []; } catch { /* keep the last list while the service is unreachable */ }
  renderApps();
}
async function refreshRuntime() {
  try {
    const [vm, setup, wins] = await Promise.all([api("/api/vm/status"), api("/api/provision/status"), api("/api/windows")]);
    state.runtime = setup && setup.vm_exists === false ? "not_installed" : vm.state;
    state.setup = setup; state.vm = vm;
    state.running = new Set(Array.isArray(wins) ? wins.map((w) => w.title) : []);
  } catch { state.runtime = "unreachable"; state.vm = null; }
  if (state.vm && state.vm.working_set_mb) { memHist.push(state.vm.working_set_mb); if (memHist.length > MAX_SAMPLES) memHist.shift(); }
  renderStatus(); renderPerf();
  renderApps();
  if (deskAvailable !== false) refreshDesktop(); else renderDesktop();
  refreshProfiles(); refreshSession();
}

// The runtime's disk speed matters more than anything else. Say so once if it's a hard disk.
async function checkStorage() {
  let s; try { s = await api("/api/system/storage"); } catch { return; }
  if (!s || !s.drive) return;
  $("storage-row").hidden = false;
  $("storage-note").textContent = s.slow
    ? `The runtime is on a hard disk (${s.drive}). Mac apps start much faster from an SSD.`
    : `The runtime is on ${s.drive}${s.bus === "nvme" ? " (NVMe SSD)" : s.bus === "usb" ? " (USB drive)" : ""}.`;
  let seen = false; try { seen = sessionStorage.getItem("wsm-slow-disk") === "1"; } catch {}
  if (s.slow && !seen) {
    toast(`Mac apps are on a hard disk (${s.drive}), so they'll start slowly. An SSD makes them start in seconds.`);
    try { sessionStorage.setItem("wsm-slow-disk", "1"); } catch {}
  }
}

$("free-space").onclick = async () => {
  const r = await api("/api/vm/compact", { method: "POST" }).catch(() => null);
  toast(r && r.ok ? "WSM will free up space the next time no Mac app is open for a few minutes." : (r && r.error) || "Couldn't schedule that. Try again.", r && r.ok ? "ok" : "bad");
};

refreshApps();
refreshRuntime();
pollInstall();
checkStorage();
setInterval(refreshRuntime, 2500);
refreshHost(); setInterval(refreshHost, 5000);
// Pick up App Store registrations even if an automatic job starts and finishes between polls.
setInterval(refreshApps, 10000);
refreshRunningCount(); setInterval(refreshRunningCount, 10000);

// Deep link: WsmManager.exe --settings opens straight to Settings.
{ const h = location.hash.slice(1); if (VIEWS.includes(h)) showView(h, false); }
