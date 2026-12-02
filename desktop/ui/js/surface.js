(() => {
  const UI = window.SpinelUI;
  if (!UI) return;

  if (UI.mode === "guide") {
    const { sendCommand } = UI;
    window.__spinelGuideState = (data) => {
      if (!data) return;
      const eng = data.engine || {};
      const mcps = data.mcp_clients || {};
      const mcpCount = Object.values(mcps).filter((c) => c && c.installed).length;
      const chip = document.getElementById("guide-status-chip");
      const banner = document.getElementById("guide-alert-banner");
      const title = document.getElementById("guide-alert-title");
      const desc = document.getElementById("guide-alert-desc");
      const mcpChip = document.getElementById("guide-mcp-count-chip");
      const goBtn = document.getElementById("btn-guide-go-config");

      if (mcpChip) {
        mcpChip.textContent = mcpCount > 0 ? `MCP 客户端：已写入 ${mcpCount} 个` : "MCP 客户端：尚未一键写入（可选）";
      }

      if (banner) {
        banner.classList.remove("is-warn", "is-ok");
        if (!eng.has_key) {
          banner.classList.add("is-warn");
          if (chip) {
            chip.textContent = "待配置 DeepSeek API";
            chip.className = "status-chip warn";
          }
          if (title) title.textContent = "⚠️ 尚未配置 DeepSeek / 外部大模型 API Key";
          if (desc) desc.textContent = "目前 Alt+Space「? 问 AI」尚未启用。点击右侧立即填入 API Key（以 0600 本地隔离保存），或先试看免密钥瞬态卡片！";
          if (goBtn) goBtn.textContent = "立即去配置 API Key";
        } else if (!eng.enabled) {
          banner.classList.add("is-warn");
          if (chip) {
            chip.textContent = "密钥已存（待启用）";
            chip.className = "status-chip";
          }
          if (title) title.textContent = "🔑 已检测到 API Key，但尚未开启 Alt+Space 意图路由开关";
          if (desc) desc.textContent = `当前模型 ${eng.model || "deepseek-chat"}（${eng.key_masked || "sk-***"}），去设置打开开关即可立即体验。`;
          if (goBtn) goBtn.textContent = "去开启路由开关";
        } else {
          banner.classList.add("is-ok");
          if (chip) {
            chip.textContent = `${eng.model || "DeepSeek"} 已就绪`;
            chip.className = "status-chip ok";
          }
          if (title) title.textContent = `✅ Spinel AI 意图引擎已就绪 (${eng.model || "deepseek-chat"})`;
          if (desc) desc.textContent = "现在可按 Alt+Space 输入「? 为什么电脑有点卡」亲自体验，或点击右上「测试瞬态卡片预览」。";
          if (goBtn) goBtn.textContent = "打开 AI 设置";
        }
      }
    };

    window.addEventListener("keydown", (ev) => {
      if (ev.key === "Escape") sendCommand("guide:close");
    });
    sendCommand("guide:status");
    return;
  }

  if (UI.mode !== "surface") return;

  const { params, sendCommand, showFeedback, setSwitchState, enhanceSelect } = UI;
  let activeSpec = null;
  let controlValues = {};
  let activeUndoId = "";

  const titleEl = document.getElementById("surface-title");
  const subEl = document.getElementById("surface-subtitle");
  const badgeEl = document.getElementById("surface-badge");
  const sourceEl = document.getElementById("surface-source");
  const dotEl = document.getElementById("surface-tone-dot");
  const loadingCard = document.getElementById("surface-loading-card");
  const loadingTitle = document.getElementById("surface-loading-title");
  const loadingSub = document.getElementById("surface-loading-sub");
  const blocksHost = document.getElementById("surface-blocks");
  const actionsBar = document.getElementById("surface-actions-bar");
  const undoBar = document.getElementById("surface-batch-undo-bar");
  const undoMsg = document.getElementById("surface-batch-undo-msg");

  function setToneDot(tone) {
    if (!dotEl) return;
    dotEl.className = "surface-tone-dot";
    if (tone === "ok" || tone === "warn" || tone === "danger") {
      dotEl.classList.add(`is-${tone}`);
    } else {
      dotEl.classList.add("is-info");
    }
  }

  function submitSurface(actionId, cmd = "", cancelled = false) {
    const payload = {
      id: (activeSpec && activeSpec.id) || params.get("id") || "",
      action_id: actionId || (cancelled ? "cancel" : "confirm"),
      cmd: cmd || "",
      cancelled: Boolean(cancelled),
      values: controlValues
    };
    sendCommand(`surface:submit\n${JSON.stringify(payload)}`);
  }

  function renderSummaryBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.title) {
      const h = document.createElement("strong");
      h.className = "surface-card-title";
      h.textContent = block.title;
      card.appendChild(h);
    }
    const p = document.createElement("p");
    p.className = "surface-summary-text";
    p.textContent = block.text || "";
    card.appendChild(p);
    return card;
  }

  function renderKvMetricsBlock(block) {
    const grid = document.createElement("div");
    grid.className = "surface-kv-grid";
    const items = Array.isArray(block.items) ? block.items : [];
    items.forEach((it) => {
      const cell = document.createElement("div");
      cell.className = "surface-kv-item glass";
      const lbl = document.createElement("span");
      lbl.className = "muted-hint";
      lbl.textContent = it.label || it.key || "";
      const val = document.createElement("strong");
      val.textContent = it.value !== undefined && it.value !== null ? String(it.value) : "--";
      cell.appendChild(lbl);
      cell.appendChild(val);
      grid.appendChild(cell);
    });
    return grid;
  }

  function renderDiffBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.title || block.path) {
      const h = document.createElement("strong");
      h.className = "surface-card-title mono";
      h.textContent = block.title || block.path;
      card.appendChild(h);
    }
    const pre = document.createElement("div");
    pre.className = "surface-diff-box mono";
    const lines = String(block.text || block.diff || "").split("\n");
    lines.forEach((ln) => {
      const row = document.createElement("div");
      row.className = "surface-diff-line";
      if (ln.startsWith("+") && !ln.startsWith("+++")) row.classList.add("is-add");
      else if (ln.startsWith("-") && !ln.startsWith("---")) row.classList.add("is-del");
      else if (ln.startsWith("@@")) row.classList.add("is-hunk");
      row.textContent = ln;
      pre.appendChild(row);
    });
    card.appendChild(pre);
    return card;
  }

  function renderTableBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.caption || block.title) {
      const h = document.createElement("strong");
      h.className = "surface-card-title";
      h.textContent = block.caption || block.title;
      card.appendChild(h);
    }
    const wrap = document.createElement("div");
    wrap.className = "surface-table-wrap";
    const table = document.createElement("table");
    table.className = "surface-table";

    const cols = Array.isArray(block.columns) ? block.columns : [];
    if (cols.length) {
      const thead = document.createElement("thead");
      const tr = document.createElement("tr");
      cols.forEach((c) => {
        const th = document.createElement("th");
        th.textContent = String(c);
        tr.appendChild(th);
      });
      thead.appendChild(tr);
      table.appendChild(thead);
    }

    const tbody = document.createElement("tbody");
    const rows = Array.isArray(block.rows) ? block.rows : [];
    rows.forEach((r) => {
      const tr = document.createElement("tr");
      const arr = Array.isArray(r) ? r : Object.values(r || {});
      arr.forEach((cellVal) => {
        const td = document.createElement("td");
        td.textContent = cellVal !== undefined && cellVal !== null ? String(cellVal) : "";
        tr.appendChild(td);
      });
      tbody.appendChild(tr);
    });
    table.appendChild(tbody);
    wrap.appendChild(table);
    card.appendChild(wrap);
    return card;
  }

  function renderImageCompareBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.title) {
      const h = document.createElement("strong");
      h.className = "surface-card-title";
      h.textContent = block.title;
      card.appendChild(h);
    }
    const grid = document.createElement("div");
    grid.className = "surface-img-compare";

    [
      { label: block.left_label || "变更前", path: block.left_path || block.left || "" },
      { label: block.right_label || "变更后", path: block.right_path || block.right || "" }
    ].forEach((side) => {
      const pane = document.createElement("div");
      pane.className = "surface-img-pane";
      const lbl = document.createElement("span");
      lbl.className = "muted-hint";
      lbl.textContent = side.label;
      pane.appendChild(lbl);
      if (side.path && side.path.startsWith("/") && !side.path.includes("..")) {
        const img = document.createElement("img");
        img.src = `file://${encodeURI(side.path)}`;
        img.alt = side.label;
        pane.appendChild(img);
      } else {
        const empty = document.createElement("div");
        empty.className = "muted-hint";
        empty.textContent = side.path || "无本地图片路径";
        pane.appendChild(empty);
      }
      grid.appendChild(pane);
    });
    card.appendChild(grid);
    return card;
  }

  function renderControlsBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.title) {
      const h = document.createElement("strong");
      h.className = "surface-card-title";
      h.textContent = block.title;
      card.appendChild(h);
    }
    const list = document.createElement("div");
    list.className = "perf-row-list";
    const items = Array.isArray(block.items) ? block.items : [];
    items.forEach((ctrl, idx) => {
      const cid = String(ctrl.id || `ctrl_${idx}`);
      const ctype = String(ctrl.type || "text");
      if (ctrl.value !== undefined) controlValues[cid] = ctrl.value;

      const row = document.createElement("div");
      row.className = "perf-row";
      const info = document.createElement("div");
      info.className = "perf-row-info";
      const strong = document.createElement("strong");
      strong.textContent = ctrl.label || cid;
      info.appendChild(strong);
      if (ctrl.hint) {
        const hint = document.createElement("span");
        hint.className = "muted-hint";
        hint.textContent = ctrl.hint;
        info.appendChild(hint);
      }
      row.appendChild(info);

      if (ctype === "switch") {
        let checked = Boolean(ctrl.value);
        controlValues[cid] = checked;
        const sw = document.createElement("button");
        sw.type = "button";
        sw.className = "sp-switch";
        sw.setAttribute("role", "switch");
        const thumb = document.createElement("span");
        thumb.className = "sp-switch-thumb";
        sw.appendChild(thumb);
        setSwitchState(sw, checked);
        sw.addEventListener("click", () => {
          checked = !checked;
          controlValues[cid] = checked;
          setSwitchState(sw, checked);
        });
        row.appendChild(sw);
      } else if (ctype === "slider") {
        const wrap = document.createElement("div");
        wrap.className = "surface-slider-wrap";
        const rng = document.createElement("input");
        rng.type = "range";
        rng.min = ctrl.min !== undefined ? String(ctrl.min) : "0";
        rng.max = ctrl.max !== undefined ? String(ctrl.max) : "100";
        rng.step = ctrl.step !== undefined ? String(ctrl.step) : "1";
        rng.value = ctrl.value !== undefined ? String(ctrl.value) : rng.min;
        controlValues[cid] = Number(rng.value);
        const valSpan = document.createElement("span");
        valSpan.className = "status-chip";
        valSpan.textContent = `${rng.value}${ctrl.unit || ""}`;
        rng.addEventListener("input", () => {
          controlValues[cid] = Number(rng.value);
          valSpan.textContent = `${rng.value}${ctrl.unit || ""}`;
        });
        wrap.appendChild(rng);
        wrap.appendChild(valSpan);
        row.appendChild(wrap);
      } else if (ctype === "select") {
        const sel = document.createElement("select");
        sel.className = "spinel-select set-select-md";
        const opts = Array.isArray(ctrl.options) ? ctrl.options : [];
        opts.forEach((o) => {
          const opt = document.createElement("option");
          if (typeof o === "object" && o !== null) {
            opt.value = String(o.value ?? o.label ?? "");
            opt.textContent = String(o.label ?? o.value ?? "");
          } else {
            opt.value = String(o);
            opt.textContent = String(o);
          }
          sel.appendChild(opt);
        });
        if (ctrl.value !== undefined) sel.value = String(ctrl.value);
        controlValues[cid] = sel.value;
        sel.addEventListener("change", () => {
          controlValues[cid] = sel.value;
        });
        row.appendChild(sel);
        setTimeout(() => enhanceSelect(sel), 0);
      } else {
        const inp = document.createElement("input");
        inp.type = "text";
        inp.className = "modal-input surface-ctrl-text";
        inp.value = ctrl.value !== undefined ? String(ctrl.value) : "";
        inp.placeholder = ctrl.placeholder || "";
        controlValues[cid] = inp.value;
        inp.addEventListener("input", () => {
          controlValues[cid] = inp.value;
        });
        row.appendChild(inp);
      }

      list.appendChild(row);
    });
    card.appendChild(list);
    return card;
  }

  function renderNoteBlock(block) {
    const p = document.createElement("div");
    p.className = "surface-note";
    p.textContent = block.text || "";
    return p;
  }

  window.__spinelSurfaceLoading = (queryText) => {
    loadingCard?.classList.remove("hidden");
    undoBar?.classList.add("hidden");
    document.getElementById("surface-feedback")?.classList.add("hidden");
    if (loadingTitle) loadingTitle.textContent = queryText ? `正在编译「${queryText}」...` : "正在编译瞬态交互界面...";
    if (loadingSub) loadingSub.textContent = "匹配内建声明式技能 -> 收集精简安全上下文 -> 通过外部大模型生成卡片";
    if (blocksHost) blocksHost.textContent = "";
    if (actionsBar) {
      actionsBar.textContent = "";
      const cancelBtn = document.createElement("button");
      cancelBtn.type = "button";
      cancelBtn.className = "btn";
      cancelBtn.textContent = "取消";
      cancelBtn.addEventListener("click", () => submitSurface("cancel", "", true));
      actionsBar.appendChild(cancelBtn);
    }
  };

  window.__spinelSurfaceFeedback = (ok, msg) => {
    loadingCard?.classList.add("hidden");
    showFeedback("surface-feedback", msg || "", !ok);
  };

  window.__spinelSurfaceBatchDone = (undoId, summary) => {
    activeUndoId = undoId || "";
    if (undoMsg) undoMsg.textContent = summary || "批处理操作已完成";
    undoBar?.classList.remove("hidden");
    if (actionsBar) {
      actionsBar.textContent = "";
      const doneBtn = document.createElement("button");
      doneBtn.type = "button";
      doneBtn.className = "btn primary";
      doneBtn.textContent = "完成并销毁窗口";
      doneBtn.addEventListener("click", () => submitSurface("done", "", true));
      actionsBar.appendChild(doneBtn);
    }
  };

  window.__spinelSurfaceLoad = (spec) => {
    if (!spec || typeof spec !== "object") return;
    activeSpec = spec;
    controlValues = {};
    activeUndoId = "";
    loadingCard?.classList.add("hidden");
    undoBar?.classList.add("hidden");
    document.getElementById("surface-feedback")?.classList.add("hidden");

    if (titleEl) titleEl.textContent = spec.title || "Spinel AI 瞬态界面";
    if (subEl) subEl.textContent = spec.subtitle || "按需编译生成 · 确认或关闭后立即销毁";
    if (badgeEl) badgeEl.textContent = spec.badge || "SURFACE";
    if (sourceEl) sourceEl.textContent = spec.source || "SpinelOS";
    setToneDot(spec.tone || "info");

    if (blocksHost) {
      blocksHost.textContent = "";
      const blocks = Array.isArray(spec.blocks) ? spec.blocks : [];
      blocks.forEach((b) => {
        if (!b || !b.type) return;
        let el = null;
        if (b.type === "summary") el = renderSummaryBlock(b);
        else if (b.type === "kv_metrics") el = renderKvMetricsBlock(b);
        else if (b.type === "diff") el = renderDiffBlock(b);
        else if (b.type === "table_preview") el = renderTableBlock(b);
        else if (b.type === "image_compare") el = renderImageCompareBlock(b);
        else if (b.type === "controls") el = renderControlsBlock(b);
        else if (b.type === "note") el = renderNoteBlock(b);
        if (el) blocksHost.appendChild(el);
      });
    }

    if (actionsBar) {
      actionsBar.textContent = "";
      const actions = Array.isArray(spec.actions) && spec.actions.length
        ? spec.actions
        : [{ id: "confirm", label: "确认", tone: "primary" }, { id: "cancel", label: "取消", tone: "default" }];
      actions.forEach((act) => {
        const btn = document.createElement("button");
        btn.type = "button";
        btn.className = "btn";
        if (act.tone === "primary") btn.classList.add("primary");
        else if (act.tone === "danger") btn.classList.add("danger");
        btn.textContent = act.label || act.id;
        btn.addEventListener("click", () => {
          const isCancel = act.id === "cancel" && !act.cmd;
          submitSurface(act.id, act.cmd || "", isCancel);
        });
        actionsBar.appendChild(btn);
      });
    }
  };

  document.getElementById("btn-surface-close")?.addEventListener("click", () => {
    submitSurface("cancel", "", true);
  });
  document.getElementById("btn-surface-batch-undo")?.addEventListener("click", () => {
    sendCommand(`batch:undo:${activeUndoId}`);
    undoBar?.classList.add("hidden");
  });
  window.addEventListener("keydown", (ev) => {
    if (ev.key === "Escape") {
      submitSurface("cancel", "", true);
    }
  });

  const initialId = params.get("id");
  const isLoading = params.get("loading") === "1";
  if (isLoading) {
    window.__spinelSurfaceLoading("");
    sendCommand("surface:get:active");
  } else if (initialId) {
    sendCommand(`surface:get:${initialId}`);
  } else {
    sendCommand("surface:get:active");
  }
})();
