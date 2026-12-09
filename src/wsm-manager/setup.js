"use strict";
// First-time setup. The user picks resources, reviews the plan and presses Install (which is also
// the acceptance of Apple's license, stated right above the button), then watches progress.
// Every technical step (download, disks, installer, macOS first boot) happens out of sight.
const API = location.origin;
const pane = document.getElementById("pane");
const bar = document.getElementById("cmdbar");
const steps = ["welcome", "runtime", "review", "install"];
const S = { step: "welcome", runtime: "full", accepted: false, env: null, res: null, resChoice: null, resWarn: "",
            timer: null, failures: 0, sawActive: false, idleCount: 0, startedAt: 0, lastState: null };
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

// A request that never throws: a daemon that is restarting looks like { __offline: true }.
async function api(path, opts) {
  try {
    const r = await fetch(API + path, opts);
    try { return await r.json(); } catch { return {}; }
  } catch { return { __offline: true }; }
}
const gb = (b) => (b / 1e9).toFixed(1).replace(/\.0$/, "") + " GB";
const mins = (m) => (m >= 120 ? `${Math.round(m / 60)} hours` : `${m} minutes`);
const gib = (mib) => (mib / 1024).toFixed(mib % 1024 ? 1 : 0) + " GB";
const icon = (n) => `<svg class="i" aria-hidden="true"><use href="/ui/icons.svg#i-${n}"/></svg>`;
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
const store = {
  get() { try { return Number(localStorage.getItem("wsm-setup-start")) || 0; } catch { return 0; } },
  set(v) { try { v ? localStorage.setItem("wsm-setup-start", String(v)) : localStorage.removeItem("wsm-setup-start"); } catch {} },
};

function syncRail(step) {
  const cur = steps.indexOf(step);
  document.querySelectorAll("#steps li").forEach((li) => {
    const i = steps.indexOf(li.dataset.step);
    li.classList.toggle("done", i < cur || step === "done");
    if (i === cur && step !== "done") li.setAttribute("aria-current", "step"); else li.removeAttribute("aria-current");
  });
}

async function go(step) {
  clearTimeout(S.timer);
  S.step = step;
  syncRail(step);
  bar.replaceChildren();
  await VIEWS[step]();
  pane.scrollTop = 0;
  const h = pane.querySelector("h2"); if (h) { h.tabIndex = -1; h.focus({ preventScroll: true }); }
}

function view(html) { pane.innerHTML = `<div>${html}</div>`; return pane.firstElementChild; }

// Buttons go in the command bar at the bottom. Order given is left to right; the primary is last.
function foot(...buttons) {
  bar.replaceChildren();
  for (const [label, fn, primary, disabled] of buttons) {
    const b = document.createElement("button"); b.type = "button"; b.className = "btn" + (primary ? " primary" : "");
    b.textContent = label; b.onclick = fn; b.disabled = !!disabled; bar.appendChild(b);
  }
  return bar;
}
function notice(tone, title, text, where) {
  const d = document.createElement("div");
  d.className = "notice"; d.dataset.tone = tone;
  if (tone === "bad") d.setAttribute("role", "alert");
  d.innerHTML = `${icon(tone === "bad" ? "error" : tone === "ok" ? "check" : "warn")}<div><b>${esc(title)}</b>${text ? esc(text) : ""}</div>`;
  (where || pane.firstElementChild).appendChild(d);
  return d;
}

const MEM_CHOICES = [[4096, "Light use"], [5120, "Recommended"], [6144, ""], [8192, "Heavier apps"], [12288, ""], [16384, "Development tools"], [24576, ""]];
const CPU_CHOICES = [[2, "Minimum"], [4, "Recommended"], [6, ""], [8, "Heavier apps"], [12, ""]];

const VIEWS = {
  async welcome() {
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env && !S.env.__offline ? S.env : {};
    const root = view(`
      <h2>Set up macOS for WSM</h2>
      <p class="lede">WSM runs Mac apps inside a private macOS runtime on this PC. Each app opens in its own Windows window. This sets up that runtime once.</p>
      <ul class="points">
        <li>${icon("window")}<div><b>Apps get their own windows</b><span>No macOS desktop. Apps appear on your Windows desktop, in Start and on the taskbar.</span></div></li>
        <li>${icon("chip")}<div><b>Memory only while apps are open</b><span>macOS rests or shuts down when you are done, and Windows gets the memory back.</span></div></li>
        <li>${icon("drop")}<div><b>${e.reuse_installer ? "Nothing to download" : "Downloaded from Apple"}</b><span>${e.reuse_installer
          ? "The macOS installer is already on this PC."
          : `About ${gb(e.download_bytes || 13.1e9)}. WSM downloads macOS directly from Apple and never redistributes it.`} Setup takes about ${mins(e.minutes || 45)} and about ${gb(e.disk_needed_bytes || 40e9)} of free space while it runs.</span></div></li>
      </ul>`);
    if (S.env && S.env.__offline) notice("bad", "Can't reach WSM's background service", "Close and reopen WSM, then try again.", root);
    foot(["Continue", () => go("runtime"), true, !!(S.env && S.env.__offline)]);
  },

  async runtime() {
    S.res = S.res || await api("/api/settings/resources");
    const r = S.res && S.res.cpus ? S.res : null;
    if (r && !S.resChoice) S.resChoice = { memory_mib: r.memory_mib, cpus: r.cpus };
    const root = view(`
      <h2>Choose resources</h2>
      <p class="lede">How much of this PC macOS may use. The defaults suit most Mac apps, and you can change them later in Settings.</p>
      <div id="res-groups"></div>
      <div class="mode"><div><b>Full compatibility</b><div class="d">Runs every macOS framework and service, so the widest range of apps works. A lightweight mode is planned.</div></div><span class="tag">Selected</span></div>`);
    const groups = root.querySelector("#res-groups"); groups.style.display = "grid"; groups.style.gap = "var(--s5)";
    if (!r) {
      groups.innerHTML = `<p class="fine">Memory and CPU choices aren't available right now. Setup uses the defaults: 5 GB of memory and 4 CPU cores.</p>`;
    } else {
      const memOpts = MEM_CHOICES.filter(([m]) => m <= r.max_mib || m === r.memory_mib);
      if (!memOpts.some(([m]) => m === r.memory_mib)) memOpts.push([r.memory_mib, "Current"]);
      const cpuOpts = CPU_CHOICES.filter(([c]) => c <= r.max_cpus || c === r.cpus);
      if (!cpuOpts.some(([c]) => c === r.cpus)) cpuOpts.push([r.cpus, "Current"]);
      const group = (id, title, desc, opts, key, fmt) => {
        const g = document.createElement("div"); g.className = "opt-group";
        g.innerHTML = `<div class="t" id="${id}-t">${title}</div><div class="d">${desc}</div><div class="chips" role="radiogroup" aria-labelledby="${id}-t"></div>`;
        const chips = g.querySelector(".chips");
        opts.sort((a, b) => a[0] - b[0]).forEach(([v, note]) => {
          const c = document.createElement("button"); c.type = "button"; c.className = "chip"; c.setAttribute("role", "radio"); c.dataset.v = v;
          c.innerHTML = `<b>${fmt(v)}</b><small>${note || "&nbsp;"}</small>`;
          c.onclick = () => { S.resChoice[key] = v; sync(); };
          chips.appendChild(c);
        });
        const sync = () => chips.querySelectorAll(".chip").forEach((c) => { const on = Number(c.dataset.v) === S.resChoice[key]; c.setAttribute("aria-checked", String(on)); c.tabIndex = on ? 0 : -1; });
        chips.addEventListener("keydown", (ev) => {
          const all = [...chips.querySelectorAll(".chip")], i = all.indexOf(document.activeElement);
          const d = ev.key === "ArrowRight" || ev.key === "ArrowDown" ? 1 : ev.key === "ArrowLeft" || ev.key === "ArrowUp" ? -1 : 0;
          if (!d || i < 0) return;
          ev.preventDefault(); const n = all[(i + d + all.length) % all.length]; n.click(); n.focus();
        });
        sync(); return g;
      };
      groups.appendChild(group("mem", "Memory",
        "macOS reserves this much only while it runs. When it is resting or shut down, Windows gets it back. 5 GB is enough for Safari, Notes and most apps. Choose 8 GB or more for Xcode, video or design tools.",
        memOpts, "memory_mib", gib));
      groups.appendChild(group("cpu", "CPU cores",
        "How many cores macOS can use at once. More cores speed up builds and exports but leave Windows less while they run. 4 is enough for most apps.",
        cpuOpts, "cpus", (v) => `${v} cores`));
      const hostNote = document.createElement("p"); hostNote.className = "fine";
      hostNote.textContent = `This PC has ${gib(r.host_mib)} of memory and ${r.host_cpus} logical cores.` +
        (r.host_mib <= 8192 ? " With this little memory, keep macOS at 4 or 5 GB so Windows stays responsive." : "");
      groups.appendChild(hostNote);
    }
    foot(["Back", () => go("welcome")], ["Continue", () => go("review"), true]);
  },

  async review() {
    S.env = S.env && !S.env.__offline ? S.env : await api("/api/setup/plan");
    const e = S.env || {};
    const reuse = e.reuse_installer;
    const lowSpace = typeof e.free_bytes === "number" && e.free_bytes < (e.disk_needed_bytes || 40e9);
    const whpxUnavailable = e.whpx_ready === false;
    const DRIVE_KIND = { nvme: "NVMe SSD (fast)", ssd: "SSD (fast)", hdd: "Hard disk (slow)", usb: "USB drive (slow)" };
    const rc = S.resChoice;
    const root = view(`
      <h2>Review and install</h2>
      <p class="lede">${reuse ? "Everything needed is already on this PC, so nothing will be downloaded." : "WSM downloads macOS directly from Apple."}</p>
      <dl class="facts">
        <div><dt>Runtime</dt><dd>${esc(e.macos_name || "macOS Tahoe")}</dd></div>
        <div><dt>Download</dt><dd>${reuse ? "Nothing" : gb(e.download_bytes || 0)}</dd></div>
        <div><dt>Space needed</dt><dd>About ${gb(e.disk_needed_bytes || 40e9)} on ${esc(e.drive || "the drive")} during setup, about 20 GB afterwards</dd></div>
        <div><dt>Free space</dt><dd>${e.free_bytes ? gb(e.free_bytes) : "–"}</dd></div>
        ${DRIVE_KIND[e.drive_kind] ? `<div><dt>Drive</dt><dd>${DRIVE_KIND[e.drive_kind]}</dd></div>` : ""}
        <div><dt>Storage folder</dt><dd class="path" id="storage-path"></dd></div>
        ${rc ? `<div><dt>Resources</dt><dd>${gib(rc.memory_mib)} memory, ${rc.cpus} CPU cores</dd></div>` : ""}
        <div><dt>Time</dt><dd>About ${mins(e.minutes || 45)}. Keep the PC plugged in and awake.</dd></div>
      </dl>
      <div><button class="btn" id="choose-storage" type="button">Choose storage location</button></div>
      <div id="alerts" style="display:grid;gap:var(--s3)"></div>
      <p class="fine">By selecting Install you agree to Apple's
        <a href="https://www.apple.com/legal/sla/" target="_blank" rel="noopener">macOS Software License Agreement</a>.
        WSM downloads macOS directly from Apple and never redistributes it. You can use your PC normally during setup.</p>`);
    document.getElementById("storage-path").textContent = e.storage_path || e.drive || "Default location";
    const alerts = root.querySelector("#alerts");
    if (e.drive_kind === "hdd" || e.drive_kind === "usb") {
      // macOS installs and runs from many small reads and writes: on a hard disk or USB drive
      // setup takes about twice as long and apps open far slower afterwards.
      const what = e.drive_kind === "usb" ? "a USB drive" : "a hard disk";
      notice("warn", `${e.drive || "This drive"} is ${what}`,
        `Setup takes about twice as long on it, and Mac apps open noticeably slower afterwards.` +
        (e.fast_drive ? ` ${e.fast_drive} is ${e.fast_drive_kind === "nvme" ? "an NVMe SSD" : "an SSD"} with ${gb(e.fast_drive_free)} free. Choose a folder there with "Choose storage location" for the fastest setup.`
                      : " An SSD with enough free space makes setup and macOS much faster."), alerts);
    }
    document.getElementById("choose-storage").onclick = async (event) => {
      event.currentTarget.disabled = true;
      const result = await api("/api/setup/storage", { method: "POST" });
      if (result.ok) { S.env = null; await go("review"); }
      else {
        event.currentTarget.disabled = false;
        if (result.error) { alerts.querySelector("#storage-error")?.remove(); notice("bad", "Couldn't change the storage location", result.error, alerts).id = "storage-error"; }
      }
    };
    if (e.emulated) {
      notice("warn", "This PC has an ARM processor", "Windows can't run Intel macOS directly on it, so WSM emulates the processor. Setup takes several hours and apps run several times slower than on an Intel or AMD PC.", alerts);
    }
    if (whpxUnavailable) {
      notice("bad", "Windows Hypervisor Platform is not available", e.whpx_problem || "Turn it on in Windows Features and restart Windows. If it still does not work, check virtualization in BIOS/UEFI and make sure the Windows hypervisor can start.", alerts);
    }
    if (lowSpace) {
      notice("bad", `Not enough free space on ${e.drive || "this drive"}`, `Setup needs about ${gb(e.disk_needed_bytes || 40e9)} and ${gb(e.free_bytes || 0)} is free. Free some space or choose another storage location.`, alerts);
    }
    foot(["Back", () => go("runtime")],
         ...(whpxUnavailable ? [["Check again", async () => { S.env = null; await go("review"); }]] : []),
         ["Install macOS", () => { S.accepted = true; startInstall(); }, true, lowSpace || whpxUnavailable]);
  },

  install() {
    const root = view(`
      <h2>Setting up macOS</h2>
      <p class="lede">You can close this window. Setup carries on in the background, and this page picks up where it is when you open it again.</p>
      <div class="prog" role="group" aria-label="Setup progress">
        <div class="prog-top"><span class="big" id="stage-title">Starting</span><span class="num" id="pct"></span></div>
        <div class="bar working" id="bar" role="progressbar" aria-valuemin="0" aria-valuemax="100" aria-label="Overall progress"><i></i></div>
        <div class="detail" id="detail"></div>
        <div class="prog-meta num" id="meta"></div>
      </div>
      <ol class="stages" id="phases">
        ${PHASES.map((p, i) => `<li data-i="${i}"><span class="mark">${icon("check")}</span><span>${p.name}</span><span class="when" id="when-${i}"></span></li>`).join("")}
      </ol>
      <div id="err" style="display:grid;gap:var(--s3)"></div>`);
    if (S.resWarn) notice("warn", "Using default resources", S.resWarn, root.querySelector("#err"));
    S.failures = 0; S.idleCount = 0; S.sawActive = false;
    if (!S.startedAt) S.startedAt = store.get();
    poll();
  },

  done() {
    store.set(0);
    view(`
      <div class="done-mark" aria-hidden="true">${icon("check")}</div>
      <h2>macOS is ready</h2>
      <p class="lede">The runtime is installed and WSM is set up. Install your first Mac app by choosing a <kbd>.dmg</kbd>, <kbd>.pkg</kbd> or <kbd>.zip</kbd> file in WSM, by dropping it on the WSM window, or by double-clicking it in File Explorer.</p>
      <ul class="points">
        <li>${icon("apps")}<div><b>Safari and the App Store are already listed</b><span>Add them from the library. Apps you download in the App Store join the library by themselves.</span></div></li>
        <li>${icon("settings")}<div><b>Resources and startup are in Settings</b><span>Change memory, CPU cores and whether WSM starts with Windows at any time.</span></div></li>
      </ul>`);
    foot(["Open WSM", () => (location.href = "/"), true]);
  },
};

// The checklist. "states" are the daemon's setup states that belong to each stage.
const PHASES = [
  { name: "Check this PC", states: ["preparing", "creating"] },
  { name: "Download macOS from Apple", states: ["downloading"] },
  { name: "Install macOS", states: ["booting", "disk", "copying", "installing"] },
  { name: "First start", states: ["first_boot"] },
  { name: "Finish", states: ["finishing"] },
];
// Used only when the daemon reports a state this page doesn't know: stage by overall percent.
const stageFromPercent = (p) => (p < 3 ? 0 : p < 40 ? 1 : p < 93 ? 2 : p < 97 ? 3 : 4);

async function startInstall() {
  const rc = S.resChoice, r = S.res;
  S.resWarn = "";
  if (rc && r && (rc.memory_mib !== r.memory_mib || rc.cpus !== r.cpus)) {
    const set = await api("/api/settings/resources", { method: "POST", body: `${rc.cpus} ${rc.memory_mib}` });
    if (set.ok) S.res = { ...r, ...rc };
    else S.resWarn = "Your memory and CPU choice couldn't be saved, so setup uses the current values. Change them later in Settings.";
  }
  const r2 = await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: S.accepted }) });
  if (r2.__offline || (r2.ok === false && r2.error)) {
    bar.querySelector(".btn.primary").disabled = false;
    notice("bad", "Setup didn't start", r2.__offline ? "WSM's background service isn't responding. Close and reopen WSM." : r2.error, pane.firstElementChild);
    return;
  }
  S.startedAt = Date.now(); store.set(S.startedAt);
  go("install");
}

const pad = (n) => String(n).padStart(2, "0");
function elapsed() {
  if (!S.startedAt) return "";
  const s = Math.max(0, Math.floor((Date.now() - S.startedAt) / 1000));
  return `${Math.floor(s / 3600)}:${pad(Math.floor(s / 60) % 60)}:${pad(s % 60)}`;
}

function renderProgress(s) {
  const phases = [...document.querySelectorAll("#phases li")];
  if (!phases.length) return;
  let cur = PHASES.findIndex((p) => p.states.includes(s.state));
  if (cur < 0) cur = stageFromPercent(s.percent || 0);
  const failed = s.state === "failed", ready = s.state === "ready";
  if (failed) cur = Math.max(0, PHASES.findIndex((p) => p.states.includes(S.lastState)));
  phases.forEach((li, i) => {
    li.classList.toggle("done", ready || i < cur);
    li.classList.toggle("now", !ready && !failed && i === cur);
    li.classList.toggle("failed", failed && i === cur);
  });
  const reuse = S.env && S.env.reuse_installer;
  document.getElementById("when-1").textContent = reuse && cur > 1 ? "Already on this PC" : "";
  // Percent from the daemon is honest for installing and first start. Downloading and copying
  // report per-file or time-estimated progress, so show a moving bar and the stage instead.
  const indeterminate = s.state === "downloading" || s.state === "copying" || s.state === "preparing" || s.state === "creating" || s.state === "booting" || s.state === "disk";
  const pct = Math.max(0, Math.min(100, Math.round(s.percent || 0)));
  const b = document.getElementById("bar");
  b.classList.toggle("working", indeterminate && !failed);
  b.classList.toggle("bad", failed);
  b.firstElementChild.style.width = indeterminate && !failed ? "" : pct + "%";
  if (indeterminate || failed) b.removeAttribute("aria-valuenow"); else b.setAttribute("aria-valuenow", String(pct));
  document.getElementById("pct").textContent = failed ? "Stopped" : indeterminate ? `Step ${cur + 1} of ${PHASES.length}` : `${pct}%`;
  document.getElementById("stage-title").textContent = failed ? PHASES[cur].name : s.title || PHASES[cur].name;
  document.getElementById("detail").textContent = failed ? "" : s.detail || "";
  const est = S.env && S.env.minutes ? `About ${mins(S.env.minutes)} in total on this PC.` : "";
  const el = elapsed();
  document.getElementById("meta").textContent = failed ? "" : [est, el ? `Elapsed ${el}` : ""].filter(Boolean).join("  ·  ");
}

function showFailure(s) {
  const err = document.getElementById("err");
  err.replaceChildren();
  const where = `${S.env && S.env.storage_path ? "" : ""}logs\\provision.log in your WSM folder`;
  const n = notice("bad", "Setup stopped", s.error || "Setup stopped without a message.", err);
  const log = document.createElement("div"); log.className = "log-box";
  log.innerHTML = `<b>Log file</b><span class="path">${esc(where)}</span><span class="fine" id="report-note">Include this log, or a saved diagnostic report, when you report a problem. Reports have your user name and file paths removed.</span>`;
  err.appendChild(log);
  void n;
  foot(["Save diagnostic report", async (ev) => {
          ev.currentTarget.disabled = true;
          const r = await api("/api/diagnostics/export", { method: "POST" });
          document.getElementById("report-note").textContent = r.ok ? "Report saved to " + r.path : "Couldn't save the report.";
          ev.currentTarget.disabled = false;
        }],
       ["Try again", async () => {
          err.replaceChildren(); bar.replaceChildren();
          S.failures = 0; S.idleCount = 0;
          const r = await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: true, retry: true }) });
          if (r.__offline || r.ok === false) { showFailure({ error: r.error || "WSM's background service isn't responding. Close and reopen WSM." }); return; }
          S.startedAt = Date.now(); store.set(S.startedAt);
          poll();
        }, true]);
}

// Polls every 2 s until setup is ready or failed. Never stops on a network error: the daemon can
// restart during setup, and a dead poll loop is what left this page on "Installing" forever.
async function poll() {
  clearTimeout(S.timer);
  if (S.step !== "install") return;
  const s = await api("/api/setup/progress");
  if (S.step !== "install") return;
  const err = document.getElementById("err");
  if (s.__offline || !s.state) {
    S.failures++;
    if (S.failures >= 3 && !document.getElementById("conn")) {
      const n = notice("warn", "Lost contact with WSM", "Setup may still be running. This page keeps trying.", err); n.id = "conn";
    }
    S.timer = setTimeout(poll, 3000);
    return;
  }
  S.failures = 0; document.getElementById("conn")?.remove();
  if (s.state === "failed") { renderProgress(s); showFailure(s); return; }
  if (s.state === "ready") { renderProgress(s); setTimeout(() => go("done"), reduceMotion ? 0 : 500); return; }
  if (s.state === "idle") {
    // Nothing is running. Right after pressing Install that is a moment's lag; later it means the
    // service restarted or setup was cancelled, so say so instead of showing stale progress.
    if (++S.idleCount >= 4 && !document.getElementById("idle-note")) {
      const n = notice("warn", "WSM reports no setup in progress", S.sawActive ? "The background service may have restarted. Your progress is kept if setup can continue." : "", err); n.id = "idle-note";
      const row = document.createElement("div"); row.className = "actions";
      const again = document.createElement("button"); again.className = "btn sm"; again.type = "button"; again.textContent = "Review and start again";
      again.onclick = () => go("review"); row.appendChild(again); n.lastElementChild.appendChild(row);
    }
    S.timer = setTimeout(poll, 2000);
    return;
  }
  document.getElementById("idle-note")?.remove(); S.idleCount = 0; S.sawActive = true; S.lastState = s.state;
  renderProgress(s);
  S.timer = setTimeout(poll, 2000);
}
// Catch up immediately when the window comes back to the front.
document.addEventListener("visibilitychange", () => { if (!document.hidden && S.step === "install") poll(); });

(async () => {
  const s = await api("/api/setup/progress");
  if (s.state && s.state !== "idle" && s.state !== "failed" && s.state !== "ready") {
    S.accepted = true; S.env = await api("/api/setup/plan"); go("install");
  } else if (s.state === "failed") {
    S.accepted = true; S.env = await api("/api/setup/plan"); S.lastState = "installing"; await go("install");
  } else go(location.hash === "#done" ? "done" : "welcome");
})();
