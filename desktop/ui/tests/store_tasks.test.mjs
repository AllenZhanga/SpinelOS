import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { runInNewContext } from "node:vm";

const source = readFileSync(new URL("../js/games_store.js", import.meta.url), "utf8");
function view(mode = "store") {
  const elements = new Map(), commands = [];
  for (const prefix of ["store", "upd"]) {
    for (const suffix of ["log-wrap", "log-box", "log-title", "progress-wrap", "progress-bar", "progress-text", "progress-pct"]) {
      const classes = new Set(["hidden"]);
      elements.set(`${prefix}-${suffix}`, {
        textContent: "", style: {}, scrollHeight: 10,
        classList: { remove: name => classes.delete(name), toggle: (name, active) => active ? classes.add(name) : classes.delete(name), contains: name => classes.has(name) }
      });
    }
    elements.set(`btn-${prefix === "upd" ? "upd" : "store"}-cancel`, { textContent: "", classList: { toggle() {} } });
  }
  for (const id of ["upd-driver-chip", "upd-update-chip", "btn-sys-update"]) {
    elements.set(id, { textContent: "", style: {} });
  }
  for (const id of ["app-uninstall-dialog", "app-uninstall-title", "app-uninstall-cancel", "app-uninstall-confirm"]) {
    const classes = new Set(id === "app-uninstall-dialog" ? ["hidden"] : []);
    const element = { textContent: "", events: {}, isConnected: true,
      addEventListener(event, callback) { this.events[event] = callback; },
      focus() { document.activeElement = this; },
      classList: { add: name => classes.add(name), remove: name => classes.delete(name),
        contains: name => classes.has(name), toggle: (name, enabled) => enabled ? classes.add(name) : classes.delete(name) }
    };
    elements.set(id, element);
  }
  const state = { storeState: { apps: [], busy: false } };
  const document = { getElementById: id => elements.get(id), querySelectorAll: () => [], addEventListener() {} };
  const window = { SpinelUI: { mode, state, hooks: {}, sendCommand: command => commands.push(command) } };
  runInNewContext(source, { window, document });
  return { window, elements, commands, state, document };
}
const running = { busy: true, cancel_requested: false, protected_step: true, percent: 42, exit_code: 1,
  id: "nodejs", action: "install", log: "<img onerror=bad()>\nfixture output", label: "正在安装" };

test("new store and settings views restore a running task without sending a command", () => {
  for (const mode of ["store", "settings"]) {
    const { window, elements, commands, state } = view(mode);
    window.__spinelStoreTask(running);
    const prefix = mode === "settings" ? "upd" : "store";
    assert.equal(state.storeState.busy, true);
    assert.equal(state.storeState.active_id, "nodejs");
    assert.equal(elements.get(`${prefix}-log-box`).textContent, running.log);
    assert.equal(elements.get(`${prefix}-progress-bar`).style.width, "42%");
    assert.equal(elements.get(`btn-${prefix}-cancel`).disabled, false);
    assert.equal(commands.length, 0);
    window.__spinelStoreTask({ ...running, cancel_requested: true });
    assert.equal(elements.get(`btn-${prefix}-cancel`).disabled, true);
    assert.match(elements.get(`${prefix}-progress-text`).textContent, /安全结束/);
  }
});

test("terminal snapshots are pure presentation, bounded, and distinguish cancel/failure", () => {
  const { window, elements, commands, state } = view();
  window.__spinelStoreTask({ ...running, busy: false, action: "spinel-ota-full", exit_code: 0, log: "x".repeat(100000) });
  assert.equal(elements.get("store-log-box").textContent.length, 65536);
  assert.equal(state.storeState.busy, false);
  assert.equal(elements.get("store-progress-bar").style.width, "100%");
  assert.equal(commands.length, 0); // A replay must not repeat OTA/installation side effects.
  window.__spinelStoreTask({ ...running, busy: false, exit_code: 7 });
  assert.match(elements.get("store-log-title").textContent, /操作未完成/);
  window.__spinelStoreTask({ ...running, busy: false, action: "cancel", exit_code: 130 });
  assert.match(elements.get("store-log-title").textContent, /已停止后续步骤/);
  window.__spinelStoreLog("z".repeat(100000));
  assert.equal(elements.get("store-log-box").textContent.length, 65536);
  assert.equal(commands.length, 0);
});


test("a new operation resets a previous cancellation request", () => {
  const { window, state, commands } = view();
  window.__spinelStoreTask({ ...running, busy: false, action: "cancel", exit_code: 130, cancel_requested: true });
  window.SpinelUI.hooks.executeStoreOp("install", { id: "nodejs", backend: "native", pkg: "nodejs" });
  assert.equal(state.storeState.cancel_requested, false);
  assert.equal(state.storeState.busy, true);
  assert.equal(commands.length, 1);
  assert.match(commands[0], /^store:install/);
});


test("application refresh does not render system metadata; settings retains accurate update states", () => {
  const store = view("store");
  store.window.__spinelStoreData({ driver_summary: "fixture GPU", kernel_summary: "fixture kernel", updates_total: 2 });
  assert.equal(store.elements.get("upd-driver-chip").textContent, "");
  assert.equal(store.elements.get("upd-update-chip").textContent, "");

  const { window, elements } = view("settings");
  window.__spinelStoreData({ driver_summary: "fixture GPU", kernel_summary: "fixture kernel", updates_total: -1 });
  assert.match(elements.get("upd-driver-chip").textContent, /fixture GPU.*fixture kernel/);
  assert.match(elements.get("upd-update-chip").textContent, /未获取/);
  window.__spinelStoreData({ updates_total: 0 });
  assert.match(elements.get("upd-update-chip").textContent, /本地索引无待更新/);
  window.__spinelStoreData({ updates_total: 2, gpu_updates: ["linux 1 -> 2"] });
  assert.match(elements.get("upd-update-chip").textContent, /可更新 2 项.*1 项/);
  assert.equal(elements.get("btn-sys-update").textContent, "一键更新软件包 (2)");
  window.__spinelStoreData({ busy: false }); // Application-only data must not clear settings metadata.
  assert.match(elements.get("upd-update-chip").textContent, /可更新 2 项/);
});


test("managed program removal requires confirmation and is distinct from hiding a shortcut", () => {
  const { window, elements, commands, document } = view();
  const app = { id: "spinel-ubuntu-fixture", name: "<img src=x>示例应用", uninstall_backend: "container" };
  const dialog = elements.get("app-uninstall-dialog");
  window.SpinelUI.hooks.requestInstalledAppUninstall(app);
  assert.equal(dialog.classList.contains("hidden"), false);
  assert.equal(elements.get("app-uninstall-title").textContent, "卸载「" + app.name + "」？");
  assert.equal(commands.length, 0);
  elements.get("app-uninstall-cancel").events.click();
  assert.equal(commands.length, 0);
  assert.equal(dialog.classList.contains("hidden"), true);
  window.SpinelUI.hooks.requestInstalledAppUninstall(app);
  elements.get("app-uninstall-confirm").events.click();
  assert.equal(commands.length, 1);
  assert.match(commands[0], /^store:remove/);
  assert.match(commands[0], /backend=container/);
  assert.match(commands[0], /id=spinel-ubuntu-fixture/);
  assert.equal(dialog.classList.contains("hidden"), true);
});
