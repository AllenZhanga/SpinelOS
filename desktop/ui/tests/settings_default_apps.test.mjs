import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createRequire } from "node:module";
import { runInNewContext } from "node:vm";

const require = createRequire(import.meta.url);
const helpers = require("../js/ui_helpers.js");
const source = readFileSync(new URL("../js/settings_default_apps.js", import.meta.url), "utf8");
const navigation = readFileSync(new URL("../js/settings_core.js", import.meta.url), "utf8");
function createSettings() {
  const commands = [], feedback = [], elements = new Map();
  class Element {
    constructor(tag) { this.tag = tag; this.children = []; this.events = {}; this.attributes = {}; this.classes = new Set(); }
    append(...children) { this.children.push(...children); }
    replaceChildren(...children) { this.children = children; }
    addEventListener(name, handler) { this.events[name] = handler; }
    setAttribute(name, value) { this.attributes[name] = value; }
    querySelectorAll(tag) { return this.children.flatMap(child => [...(child.tag === tag ? [child] : []), ...child.querySelectorAll(tag)]); }
    get classList() { return { contains: name => this.classes.has(name), toggle: (name, enabled) => enabled ? this.classes.add(name) : this.classes.delete(name) }; }
  }
  for (const id of ["default-apps-list", "btn-default-apps-refresh", "tab-default-apps", "tab-wifi", "settings-page-title"]) elements.set(id, new Element("div"));
  elements.get("tab-default-apps").classes.add("hidden");
  const document = {
    events: {}, hidden: false, getElementById: id => elements.get(id), createElement: tag => new Element(tag),
    querySelectorAll: () => [], addEventListener(name, handler) { this.events[name] = handler; }
  };
  const window = { events: {}, addEventListener(name, handler) { this.events[name] = handler; },
    SpinelUI: { helpers, hooks: {}, state: {}, sendCommand: cmd => commands.push(cmd), showFeedback: (...args) => feedback.push(args) } };
  runInNewContext(navigation, { window, document });
  runInNewContext(source, { window, document });
  const list = elements.get("default-apps-list");
  return { window, document, elements, list, commands, feedback };
}
const browser = { id: "browser", label: "默认浏览器", group: "网页", current_id: "firefox.desktop", current_name: "Firefox", mixed: false,
  apps: [{ id: "chrome.desktop", name: "Chrome" }, { id: "firefox.desktop", name: '<img src=x onerror="bad()">' }] };

test("default application navigation requests actual state and refreshes only while visible", () => {
  const { window, document, elements, commands } = createSettings();
  window.events.focus();
  assert.equal(commands.length, 0);
  window.__spinelOpenSettings("default-apps");
  assert.equal(elements.get("tab-default-apps").classList.contains("hidden"), false);
  assert.equal(elements.get("tab-wifi").classList.contains("hidden"), true);
  assert.equal(elements.get("settings-page-title").textContent, "默认应用");
  assert.equal(commands.pop(), "settings:default-apps-get");
  window.events.focus();
  assert.equal(commands.pop(), "settings:default-apps-get");
  document.hidden = true;
  document.events.visibilitychange();
  assert.equal(commands.length, 0);
  window.__spinelOpenSettings("wifi"); commands.length = 0;
  window.events.focus();
  assert.equal(commands.length, 0);
});

test("selection is accessible, uses literal app labels, and waits for confirmed state", () => {
  const { window, list, commands, feedback } = createSettings();
  window.__spinelDefaultApps([browser]);
  const select = list.querySelectorAll("select")[0];
  assert.equal(select.value, "firefox.desktop");
  assert.equal(select.attributes["aria-label"], "默认浏览器");
  assert.equal(list.querySelectorAll("label")[0].htmlFor, select.id);
  assert.equal(list.querySelectorAll("option")[1].textContent, browser.apps[1].name);
  assert.equal(list.querySelectorAll("img").length, 0);
  select.value = "chrome.desktop"; select.events.change();
  assert.equal(JSON.stringify(commands.pop()), JSON.stringify({ method: "settings:default-apps-set", params: { type: "browser", app: "chrome.desktop" } }));
  assert.equal(select.disabled, true);
  select.events.change();
  assert.equal(commands.length, 0);
  assert.equal(feedback.at(-1)[1], "正在保存…");
  window.__spinelDefaultAppsFeedback(false, "无法保存");
  assert.equal(feedback.at(-1)[2], true);
  assert.equal(commands.pop(), "settings:default-apps-get");
  window.__spinelDefaultApps([browser]);
  assert.equal(list.querySelectorAll("select")[0].value, "firefox.desktop");
  assert.equal(list.querySelectorAll("select")[0].disabled, false);
});

test("split browser defaults and unavailable file handlers are explicit", () => {
  const { window, list } = createSettings();
  window.__spinelDefaultApps([{ ...browser, mixed: true }, { id: "pdf", label: "PDF", group: "文档", current_id: "", apps: [] }]);
  const [web, pdf] = list.querySelectorAll("select");
  assert.equal(web.value, "");
  assert.match(web.children[0].textContent, /统一/);
  assert.equal(pdf.disabled, true);
  assert.match(pdf.children[0].textContent, /没有支持/);
  assert.equal(list.children.length, 2);
  window.__spinelDefaultApps([browser]);
  assert.equal(list.querySelectorAll("select").length, 1);
});
