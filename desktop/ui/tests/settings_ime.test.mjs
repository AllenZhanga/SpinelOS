import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createRequire } from "node:module";
import { runInNewContext } from "node:vm";

const require = createRequire(import.meta.url);
const helpers = require("../js/ui_helpers.js");
const source = readFileSync(new URL("../js/settings_core.js", import.meta.url), "utf8");

function createSettings() {
  const commands = [];
  const elements = new Map();
  for (const id of ["ime-status-chip", "ime-mode-desc", "ime-dict-status", "ime-dictionary",
    "ime-page-size", "ime-shift-switch", "btn-ime-ice", "ime-script", "ime-maintenance"]) {
    const attributes = new Map();
    const classes = new Set();
    const events = new Map();
    const options = (id === "ime-script" ? ["simp", "trad"] : (id === "ime-dictionary" ? ["builtin", "ice", "spinel"] : [])).map(value => ({
      value, hidden: value === "spinel", toggleAttribute() {}
    }));
    elements.set(id, {
      value: "", textContent: "", disabled: false, hidden: false, events, options,
      querySelector(selector) { return selector === '[value="spinel"]' ? options.find(option => option.value === "spinel") : null; },
      toggleAttribute(name, enabled) { if (name === "hidden") this.hidden = enabled; },
      classList: {
        toggle(name, enabled) { enabled ? classes.add(name) : classes.delete(name); },
        contains(name) { return classes.has(name); }
      },
      setAttribute(name, value) { attributes.set(name, value); },
      getAttribute(name) { return attributes.get(name); },
      addEventListener(name, handler) { events.set(name, handler); }
    });
  }
  const window = {
    SpinelUI: { state: {}, hooks: {}, helpers, sendCommand: (command) => commands.push(command), showFeedback() {} }
  };
  const document = {
    getElementById: (id) => elements.get(id) || null,
    querySelectorAll: () => [],
    addEventListener() {}
  };
  runInNewContext(source, { window, document });
  return { window, elements, commands };
}

test("IME settings show the selected dictionary even when Ice is installed", () => {
  const { window, elements } = createSettings();
  window.__spinelImeState({
    installed: true, running: true, active_zh: true, rime_installed: true,
    rime_ice: true, dictionary: "builtin", page_size: 5, shift_switch: false
  });
  assert.equal(elements.get("ime-dictionary").value, "builtin");
  assert.equal(elements.get("ime-dict-status").textContent, "使用本机内置词库");
  assert.equal(elements.get("ime-page-size").value, "5");
  assert.equal(elements.get("ime-shift-switch").getAttribute("aria-checked"), "false");
  assert.equal(elements.get("ime-shift-switch").classList.contains("is-on"), false);
  assert.equal(elements.get("ime-mode-desc").textContent.includes("Shift"), false);
  assert.equal(elements.get("btn-ime-ice").textContent, "更新雾凇词库");
});

test("native IME settings show owned capabilities and return cleanly to the legacy backend", () => {
  const { window, elements } = createSettings();
  window.__spinelImeState({ backend: "spinel", installed: true, running: true, active_zh: true,
    dictionary_entries: 552180, page_size: 3, shift_switch: false });
  assert.equal(elements.get("ime-status-chip").textContent, "Spinel 输入法");
  assert.equal(elements.get("ime-script").disabled, true);
  assert.equal(elements.get("ime-dictionary").value, "spinel");
  assert.equal(elements.get("ime-dictionary").disabled, true);
  assert.match(elements.get("ime-dict-status").textContent, /552[,\s]?180/);
  assert.equal(elements.get("ime-maintenance").hidden, true);
  assert.equal(elements.get("ime-page-size").disabled, false);
  window.__spinelImeState({ backend: "spinel", installed: true, running: false });
  assert.equal(elements.get("ime-page-size").disabled, true);
  assert.equal(elements.get("ime-shift-switch").disabled, true);
  window.__spinelImeState({ installed: true, running: true, rime_installed: true, dictionary: "builtin" });
  assert.equal(elements.get("ime-maintenance").hidden, false);
  assert.equal(elements.get("ime-dictionary").value, "builtin");
  assert.equal(elements.get("ime-dictionary").disabled, false);
  assert.equal(elements.get("ime-script").disabled, false);
});

test("IME controls send preferences through the bridge and wait for confirmed state", () => {
  const { window, elements, commands } = createSettings();
  window.__spinelImeState({ installed: true, running: true, rime_installed: true, shift_switch: true });
  const shift = elements.get("ime-shift-switch");
  shift.events.get("click")({ currentTarget: shift });
  assert.equal(commands.pop(), "ime:preferences-set\nshift_switch=false");
  assert.equal(shift.getAttribute("aria-checked"), "true");
  const pageSize = elements.get("ime-page-size");
  pageSize.value = "9";
  pageSize.events.get("change")({ target: pageSize });
  assert.equal(commands.pop(), "ime:preferences-set\npage_size=9");
  const dictionary = elements.get("ime-dictionary");
  dictionary.value = "ice";
  dictionary.events.get("change")({ target: dictionary });
  assert.equal(commands.pop(), "ime:mode:rime");
  window.__spinelImeState({ installed: false });
  assert.equal(shift.disabled, true);
  assert.equal(pageSize.disabled, true);
  assert.equal(dictionary.disabled, true);
});
