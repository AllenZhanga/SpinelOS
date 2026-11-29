(() => {
  const { sendCommand, showFeedback } = window.SpinelUI;
  const list = document.getElementById("default-apps-list");
  let busy = false;
  function refresh() {
    const tab = document.getElementById("tab-default-apps");
    if (!busy && tab && !tab.classList.contains("hidden")) {
      sendCommand("settings:default-apps-get");
    }
  }
  window.__spinelDefaultApps = (items) => {
    if (!list || !Array.isArray(items)) return;
    busy = false;
    list.replaceChildren();
    let lastGroup = "", rows;
    for (const item of items) {
      if (item.group !== lastGroup) {
        const section = document.createElement("section");
        section.className = "set-section";
        const heading = document.createElement("h3");
        heading.textContent = item.group;
        const head = document.createElement("div");
        head.className = "set-head";
        head.append(heading);
        rows = document.createElement("div");
        rows.className = "perf-row-list";
        section.append(head, rows);
        list.append(section);
        lastGroup = item.group;
      }
      const row = document.createElement("div");
      row.className = "perf-row";
      const info = document.createElement("div");
      info.className = "perf-row-info";
      const label = document.createElement("label");
      label.htmlFor = `default-app-${item.id}`;
      const title = document.createElement("strong");
      title.textContent = item.label;
      label.append(title);
      const hint = document.createElement("span");
      hint.className = "muted-hint";
      hint.textContent = item.mixed ? "HTTP 与 HTTPS 当前使用不同应用，选择后会统一。"
        : item.id === "browser" ? "用于 HTTP 和 HTTPS 链接；HTML 文件可单独设置。"
        : item.current_name ? `当前默认：${item.current_name}` : "尚无可用的默认应用。";
      info.append(label, hint);
      const select = document.createElement("select");
      select.id = label.htmlFor;
      select.className = "spinel-select set-select-lg";
      select.setAttribute("aria-label", item.label);
      const apps = Array.isArray(item.apps) ? item.apps : [];
      if (item.mixed || !apps.some(app => app.id === item.current_id)) {
        const option = document.createElement("option");
        option.value = "";
        option.textContent = item.mixed ? "请选择统一的默认浏览器" : apps.length ? "请选择应用" : "没有支持此类型的应用";
        select.append(option);
      }
      for (const app of apps) {
        const option = document.createElement("option");
        option.value = app.id;
        option.textContent = app.name;
        select.append(option);
      }
      select.value = item.mixed ? "" : item.current_id || "";
      select.disabled = apps.length === 0;
      select.addEventListener("change", () => {
        if (busy || !select.value) return;
        busy = true;
        list.querySelectorAll("select").forEach(control => { control.disabled = true; });
        showFeedback("default-apps-feedback", "正在保存…");
        sendCommand({ method: "settings:default-apps-set", params: { type: item.id, app: select.value } });
      });
      row.append(info, select);
      rows.append(row);
    }
  };
  window.__spinelDefaultAppsFeedback = (ok, message) => {
    busy = false;
    showFeedback("default-apps-feedback", message || (ok ? "默认应用已更新。" : "无法保存默认应用。"), !ok);
    if (!ok) sendCommand("settings:default-apps-get");
  };
  document.getElementById("btn-default-apps-refresh")?.addEventListener("click", refresh);
  window.addEventListener("focus", refresh);
  document.addEventListener("visibilitychange", () => { if (!document.hidden) refresh(); });
})();
