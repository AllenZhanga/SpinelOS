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
    "ime-page-size", "ime-shift-switch", "ime-fuzzy-pinyin", "btn-ime-ice", "ime-script", "ime-maintenance",
    "ime-dict-import-btn", "ime-dict-clear-personal-btn", "ime-dict-pack-list", "ime-phrase-list",
    "ime-phrase-word", "ime-phrase-pinyin", "ime-phrase-freq", "ime-phrase-add-btn",
    "ime-voice-enabled", "ime-voice-polish", "ime-voice-key", "ime-voice-provider", "ime-voice-endpoint", "ime-voice-model", "ime-voice-model-row",
    "ime-voice-api-key", "ime-voice-key-save", "ime-voice-key-clear", "ime-voice-key-status"]) {
    const attributes = new Map();
    const classes = new Set();
    const events = new Map();
    const options = (id === "ime-script" ? ["simp", "trad"] : (id === "ime-dictionary" ? ["builtin", "ice", "spinel"] : [])).map(value => ({
      value, hidden: value === "spinel", toggleAttribute() {}
    }));
    elements.set(id, {
      value: "", textContent: "", disabled: false, hidden: false, events, options, children: [],
      replaceChildren() { this.children = []; },
      appendChild(child) { this.children.push(child); },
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
  const makeEl = (tag) => {
    const attrs = new Map();
    const evs = new Map();
    return {
      tag, className: "", textContent: "", type: "", children: [],
      appendChild(c) { this.children.push(c); },
      setAttribute(k, v) { attrs.set(k, v); },
      getAttribute(k) { return attrs.get(k); },
      addEventListener(k, h) { evs.set(k, h); },
      events: evs
    };
  };
  const document = {
    getElementById: (id) => elements.get(id) || null,
    createElement: (tag) => makeEl(tag),
    querySelectorAll: () => [],
    addEventListener() {}
  };
  runInNewContext(source, { window, document });
  return { window, elements, commands };
}

test("IME settings show the self-developed dictionary and offline state", () => {
  const { window, elements } = createSettings();
  window.__spinelImeState({ installed: true, running: true, active_zh: true,
    dictionary_entries: 65125, page_size: 5, shift_switch: false, fuzzy_pinyin: true });
  assert.equal(elements.get("ime-status-chip").textContent, "Spinel 输入法");
  assert.match(elements.get("ime-dict-status").textContent, /65[,\s]?125/);
  assert.equal(elements.get("ime-page-size").value, "5");
  assert.equal(elements.get("ime-shift-switch").getAttribute("aria-checked"), "false");
  assert.equal(elements.get("ime-fuzzy-pinyin").getAttribute("aria-checked"), "true");
  assert.equal(elements.get("ime-mode-desc").textContent.includes("Shift"), false);
  window.__spinelImeState({ installed: true, running: false });
  assert.equal(elements.get("ime-status-chip").textContent, "未启动");
  assert.equal(elements.get("ime-page-size").disabled, true);
  assert.equal(elements.get("ime-shift-switch").disabled, true);
  assert.equal(elements.get("ime-fuzzy-pinyin").disabled, true);
});

test("voice preferences preserve credentials in the backend and clear the form immediately", () => {
  const { window, elements, commands } = createSettings();
  window.__spinelImeState({ installed: true, running: true, voice_enabled: true, voice_polish: false,
    voice_ready: true, voice_key: "Control_R", voice_provider: "deepseek" });
  assert.equal(elements.get("ime-voice-enabled").getAttribute("aria-checked"), "true");
  assert.equal(elements.get("ime-voice-polish").getAttribute("aria-checked"), "false");
  const polishBtn = elements.get("ime-voice-polish");
  polishBtn.events.get("click")({ currentTarget: polishBtn });
  assert.equal(commands.pop(), "ime:preferences-set\nvoice_polish=true");
  assert.equal(elements.get("ime-voice-key-status").textContent, "已保存当前接口凭证");
  const input = elements.get("ime-voice-api-key");
  input.value = "test-secret";
  elements.get("ime-voice-key-save").events.get("click")();
  assert.equal(commands.pop(), "ime:voice-key-set\napi_key=test-secret");
  assert.equal(input.value, "");
  elements.get("ime-voice-key-clear").events.get("click")();
  assert.equal(commands.pop(), "ime:voice-key-set\napi_key=");
  const key = elements.get("ime-voice-key"); key.value = "F8";
  key.events.get("change")({ target: key });
  assert.equal(commands.pop(), "ime:preferences-set\nvoice_key=F8");
  const provider = elements.get("ime-voice-provider"); provider.value = "openai";
  provider.events.get("change")({ target: provider });
  assert.match(commands.pop(), /voice_endpoint=https:\/\/api\.openai\.com\/v1\/audio\/transcriptions/);
  window.__spinelImeState({ installed: true, running: false });
  assert.equal(elements.get("ime-voice-key-save").disabled, true);
});

test("IME controls send preferences through the bridge and wait for confirmed state", () => {
  const { window, elements, commands } = createSettings();
  window.__spinelImeState({ installed: true, running: true, rime_installed: true, shift_switch: true, fuzzy_pinyin: false });
  const shift = elements.get("ime-shift-switch");
  shift.events.get("click")({ currentTarget: shift });
  assert.equal(commands.pop(), "ime:preferences-set\nshift_switch=false");
  assert.equal(shift.getAttribute("aria-checked"), "true");
  const fuzzy = elements.get("ime-fuzzy-pinyin");
  fuzzy.events.get("click")({ currentTarget: fuzzy });
  assert.equal(commands.pop(), "ime:preferences-set\nfuzzy_pinyin=true");
  assert.equal(fuzzy.getAttribute("aria-checked"), "false");
  const pageSize = elements.get("ime-page-size");
  pageSize.value = "9";
  pageSize.events.get("change")({ target: pageSize });
  assert.equal(commands.pop(), "ime:preferences-set\npage_size=9");
  window.__spinelImeState({ installed: false });
  assert.equal(shift.disabled, true);
  assert.equal(fuzzy.disabled, true);
  assert.equal(pageSize.disabled, true);
});

test("IME dictionary manager renders packs/phrases safely and sends IPC commands", () => {
  const { window, elements, commands } = createSettings();
  window.__spinelImeState({ installed: true, running: true, dictionary_entries: 66700, personal_entries: 42 });
  assert.match(elements.get("ime-dict-status").textContent, /个人学习 42 条/);

  elements.get("ime-dict-import-btn").events.get("click")();
  assert.equal(commands.pop(), "ime:dict-pick-import");
  elements.get("ime-dict-clear-personal-btn").events.get("click")();
  assert.equal(commands.pop(), "ime:dict-personal-clear");

  elements.get("ime-phrase-word").value = "SpinelOS";
  elements.get("ime-phrase-pinyin").value = "shi pi nuo";
  elements.get("ime-phrase-freq").value = "500000";
  elements.get("ime-phrase-add-btn").events.get("click")();
  assert.equal(commands.pop(), "ime:dict-phrase-add\nword=SpinelOS\npinyin=shi pi nuo\nfreq=500000");

  window.__spinelImeDictState({
    packs: [{ id: "pack-1", name: "技术词库", format: "scel", enabled: true, entries: 1200, added_at: "2026-12-20 14:00" }],
    custom_phrases: [{ word: "SpinelOS", pinyin: "shi pi nuo", frequency: 500000 }]
  });
  const packRow = elements.get("ime-dict-pack-list").children[0];
  const toggleBtn = packRow.children[1].children[0];
  const removeBtn = packRow.children[1].children[1];
  toggleBtn.events.get("click")();
  assert.equal(commands.pop(), "ime:dict-pack-toggle\nid=pack-1\nenabled=false");
  removeBtn.events.get("click")();
  assert.equal(commands.pop(), "ime:dict-pack-remove\nid=pack-1");

  const phraseRow = elements.get("ime-phrase-list").children[0];
  phraseRow.children[1].events.get("click")();
  assert.equal(commands.pop(), "ime:dict-phrase-remove\nword=SpinelOS\npinyin=shi pi nuo");
});
