(() => {
  const UI = window.SpinelUI;
  const { sendCommand, showFeedback, createSwitchButton } = UI;
  let items = [], busy = false, active = false, timer = null;
  const query = document.getElementById("background-search");
  const core = document.getElementById("background-show-core");
  const refreshButton = document.getElementById("background-refresh");
  function visible() { return active && !document.hidden; }
  function refresh() {
    if (!visible() || busy) return;
    busy = true;
    if (refreshButton) refreshButton.disabled = true;
    sendCommand("settings:background-get");
  }
  function poll() {
    clearInterval(timer); timer = null;
    if (visible()) timer = setInterval(refresh, 5000);
  }
  UI.hooks.backgroundTabChanged = (selected) => { active = selected; if (active) { busy = true; render(); } poll(); };
  function perform(item, action) {
    if (busy || item.protected) return;
    busy = true;
    showFeedback("background-feedback", action === "enable" || action === "disable"
      ? "正在保存自动启动设置…" : "正在更新运行状态，系统服务可能需要授权…");
    render();
    sendCommand({ method: "settings:background-set", params: { kind: item.kind, scope: item.scope, id: item.id, action } });
  }
  function element(tag, className, text) {
    const node = document.createElement(tag); node.className = className;
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function memory(item) {
    if (item.memory_bytes === null || item.memory_bytes === undefined) return "暂不可用";
    const mb = Number(item.memory_bytes) / 1048576;
    return mb < 1 && mb > 0 ? "< 1 MB" : `${mb.toFixed(mb < 10 && mb > 0 ? 1 : 0)} MB`;
  }
  function render() {
    const focus = document.activeElement?.id;
    const term = (query?.value || "").trim().toLocaleLowerCase();
    const filtered = items.filter(item => (core?.checked || !item.protected) &&
      `${item.name} ${item.id} ${item.purpose}`.toLocaleLowerCase().includes(term));
    for (const [id, login] of [["background-services", false], ["background-autostart", true]]) {
      const list = document.getElementById(id); if (!list) continue;
      list.replaceChildren();
      const group = filtered.filter(item => (item.kind === "autostart") === login);
      if (!group.length) list.append(element("div", "background-empty muted-hint", term ? "没有匹配的项目。" : "没有可显示的项目。"));
      for (const item of group) {
        const key = encodeURIComponent(`${item.kind}:${item.scope}:${item.id}`);
        const row = element("div", "background-row"); row.setAttribute("role", "listitem");
        const info = element("div", "perf-row-info");
        const title = element("div", "background-title");
        title.append(element("strong", "", item.name || item.id));
        if (item.protected) title.append(element("span", "status-chip", "系统管理"));
        else title.append(element("span", "muted-hint", item.scope === "system" ? "系统服务" : "当前账号"));
        info.append(title, element("span", "muted-hint", item.purpose), element("small", "background-unit muted-hint", item.id));
        if (item.note) info.append(element("span", "muted-hint", item.note));
        const usage = element("span", "background-memory", memory(item)); usage.title = item.memory_kind || "服务组内存";
        const runtime = element("div", "background-control");
        const states = { active: "运行中", inactive: "已停止", failed: "启动失败", activating: "启动中", deactivating: "停止中", reloading: "重载中", listening: "按需待命", unknown: "由应用管理" };
        runtime.append(element("span", "muted-hint", states[item.state] || item.state || "状态未知"));
        if (item.can_run && !item.protected) {
          const button = element("button", "btn small", item.running ? "停止" : "启动");
          button.type = "button"; button.id = `background-run-${key}`;
          button.disabled = busy || item.state === "activating" || item.state === "deactivating";
          button.setAttribute("aria-label", `${item.running ? "停止" : "启动"} ${item.name}`);
          button.addEventListener("click", () => perform(item, item.running ? "stop" : "start")); runtime.append(button);
        }
        const startup = element("div", "background-control");
        const label = login ? "登录自启" : item.scope === "user" ? "账号自启" : "开机自启";
        if (item.can_enable && !item.protected) {
          const toggle = createSwitchButton(item.enabled, `${item.name} ${label}`, () => perform(item, item.enabled ? "disable" : "enable"));
          toggle.id = `background-enable-${key}`; toggle.disabled = busy;
          startup.append(toggle, element("span", "muted-hint", item.enabled ? "已开启" : "已关闭"));
        } else {
          const labels = { static: "按需启动", indirect: "间接启动", generated: "会话管理", masked: "已屏蔽", "masked-runtime": "临时屏蔽", "enabled-runtime": "临时启用", alias: "服务别名" };
          startup.append(element("span", "muted-hint", item.protected ? "系统管理" : labels[item.startup_state] || "系统管理"));
        }
        row.append(info, usage, runtime, startup); list.append(row);
      }
    }
    if (refreshButton) refreshButton.disabled = busy;
    if (focus) document.getElementById(focus)?.focus({ preventScroll: true });
  }
  window.__spinelBackground = (data) => {
    busy = false;
    if (!data || !Array.isArray(data.items)) {
      showFeedback("background-feedback", "读取失败，请刷新重试。", true); render(); return;
    }
    items = data.items;
    if (data.message) showFeedback("background-feedback", data.message, !data.ok);
    const warning = document.getElementById("background-warning");
    if (warning) warning.textContent = (data.warnings || []).join(" ");
    render();
  };
  query?.addEventListener("input", render); core?.addEventListener("change", render);
  refreshButton?.addEventListener("click", refresh);
  document.addEventListener("visibilitychange", poll);
  window.addEventListener("focus", refresh);
})();
