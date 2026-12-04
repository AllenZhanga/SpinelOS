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
  let streamedBlockCount = 0;

  const toolbarEl = document.getElementById("surface-toolbar");
  const titleEl = document.getElementById("surface-title");
  const subEl = document.getElementById("surface-subtitle");
  const badgeEl = document.getElementById("surface-badge");
  const sourceEl = document.getElementById("surface-source");
  const dotEl = document.getElementById("surface-tone-dot");
  const streamPill = document.getElementById("surface-stream-pill");
  const streamBar = document.getElementById("surface-stream-bar");
  const streamBarText = document.getElementById("surface-stream-bar-text");
  const streamBarStats = document.getElementById("surface-stream-bar-stats");
  const loadingCard = document.getElementById("surface-loading-card");
  const loadingTitle = document.getElementById("surface-loading-title");
  const loadingSub = document.getElementById("surface-loading-sub");
  const streamMetrics = document.getElementById("surface-stream-metrics");
  const reasoningTail = document.getElementById("surface-reasoning-tail");
  const blocksHost = document.getElementById("surface-blocks");
  const actionsBar = document.getElementById("surface-actions-bar");
  const undoBar = document.getElementById("surface-batch-undo-bar");
  const undoMsg = document.getElementById("surface-batch-undo-msg");
  const refineWrap = document.getElementById("surface-refine-wrap");
  const refineInput = document.getElementById("inp-surface-refine");

  function setToneVisuals(tone) {
    const clean = (tone === "ok" || tone === "warn" || tone === "danger") ? tone : "info";
    if (dotEl) dotEl.className = `surface-tone-dot is-${clean}`;
    if (toolbarEl) {
      toolbarEl.classList.remove("tone-info", "tone-ok", "tone-warn", "tone-danger");
      toolbarEl.classList.add(`tone-${clean}`);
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
    card.className = "surface-card surface-summary-card glass";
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
      const tone = (it.tone === "ok" || it.tone === "warn" || it.tone === "danger" || it.tone === "info")
        ? `tone-${it.tone}`
        : "";
      cell.className = `surface-kv-item glass ${tone}`.trim();
      const top = document.createElement("div");
      top.className = "surface-kv-top";
      const lbl = document.createElement("span");
      lbl.className = "muted-hint";
      lbl.textContent = it.label || it.key || "";
      top.appendChild(lbl);
      if (it.tone && it.tone !== "info") {
        const dot = document.createElement("span");
        dot.className = `surface-mini-dot is-${it.tone}`;
        top.appendChild(dot);
      }
      const val = document.createElement("strong");
      val.className = "surface-kv-val";
      val.textContent = it.value !== undefined && it.value !== null ? String(it.value) : "--";
      cell.appendChild(top);
      cell.appendChild(val);

      if (it.sub) {
        const sub = document.createElement("span");
        sub.className = "surface-kv-sub muted-hint";
        sub.textContent = String(it.sub);
        cell.appendChild(sub);
      }
      if (typeof it.pct === "number" && Number.isFinite(it.pct)) {
        const clamped = Math.max(0, Math.min(100, it.pct));
        const track = document.createElement("div");
        track.className = "surface-meter-track";
        const fill = document.createElement("div");
        fill.className = `surface-meter-fill is-${it.tone || "info"}`;
        fill.style.width = `${clamped}%`;
        track.appendChild(fill);
        cell.appendChild(track);
      }
      grid.appendChild(cell);
    });
    return grid;
  }

  function renderStatusListBlock(block) {
    const card = document.createElement("div");
    card.className = "surface-card glass";
    if (block.title) {
      const h = document.createElement("strong");
      h.className = "surface-card-title";
      h.textContent = block.title;
      card.appendChild(h);
    }
    const list = document.createElement("div");
    list.className = "surface-status-list";
    const items = Array.isArray(block.items) ? block.items : [];
    items.forEach((it) => {
      const row = document.createElement("div");
      row.className = "surface-status-row";
      const st = (it.status === "ok" || it.status === "warn" || it.status === "danger") ? it.status : "info";
      const dot = document.createElement("span");
      dot.className = `surface-status-dot is-${st}`;
      const main = document.createElement("div");
      main.className = "surface-status-main";
      const title = document.createElement("strong");
      title.textContent = it.title || it.label || "";
      main.appendChild(title);
      if (it.detail || it.desc) {
        const det = document.createElement("span");
        det.className = "muted-hint";
        det.textContent = it.detail || it.desc;
        main.appendChild(det);
      }
      row.appendChild(dot);
      row.appendChild(main);
      if (it.badge) {
        const chip = document.createElement("span");
        chip.className = `status-chip ${st === "ok" ? "ok" : (st === "warn" || st === "danger" ? "warn" : "")}`.trim();
        chip.textContent = String(it.badge);
        row.appendChild(chip);
      }
      list.appendChild(row);
    });
    card.appendChild(list);
    return card;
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
        img.src = `file://${encodeURI(side.path).replace(/#/g, "%23")}`;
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

  function buildBlockElement(b) {
    if (!b || !b.type) return null;
    if (b.type === "summary") return renderSummaryBlock(b);
    if (b.type === "kv_metrics") return renderKvMetricsBlock(b);
    if (b.type === "status_list") return renderStatusListBlock(b);
    if (b.type === "diff") return renderDiffBlock(b);
    if (b.type === "table_preview") return renderTableBlock(b);
    if (b.type === "image_compare") return renderImageCompareBlock(b);
    if (b.type === "controls") return renderControlsBlock(b);
    if (b.type === "note") return renderNoteBlock(b);
    return null;
  }

  function renderActions(actionsList) {
    if (!actionsBar) return;
    actionsBar.textContent = "";
    const actions = Array.isArray(actionsList) && actionsList.length
      ? actionsList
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

  window.__spinelSurfaceLoading = (queryText) => {
    activeSpec = null;
    controlValues = {};
    streamedBlockCount = 0;
    loadingCard?.classList.remove("hidden");
    streamBar?.classList.add("hidden");
    streamPill?.classList.remove("hidden");
    if (streamPill) streamPill.textContent = "SSE 连接中";
    refineWrap?.classList.add("hidden");
    undoBar?.classList.add("hidden");
    document.getElementById("surface-feedback")?.classList.add("hidden");
    if (titleEl) titleEl.textContent = queryText ? `✦ ${queryText}` : "Spinel AI 瞬态助手";
    if (subEl) subEl.textContent = "正在通过 SSE 流式生成结构化桌面卡片...";
    if (loadingTitle) loadingTitle.textContent = queryText ? `正在编译「${queryText}」...` : "正在编译瞬态交互界面...";
    if (loadingSub) loadingSub.textContent = "匹配声明式技能 -> 采集系统安全上下文 -> DeepSeek SSE 实时推流";
    if (streamMetrics) streamMetrics.textContent = "SSE 准备中";
    if (reasoningTail) {
      reasoningTail.textContent = "";
      reasoningTail.classList.add("hidden");
    }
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

  window.__spinelSurfaceStream = (ev) => {
    if (!ev || typeof ev !== "object") return;
    streamPill?.classList.remove("hidden");
    if (streamPill) {
      streamPill.textContent = ev.blocks_ready > 0
        ? `SSE ${ev.blocks_ready} 积木`
        : "SSE 实时推流";
    }
    if (ev.status_text && loadingSub) loadingSub.textContent = ev.status_text;
    if (streamMetrics) {
      streamMetrics.textContent = `${ev.bytes_received || 0} B${ev.blocks_ready ? ` · ${ev.blocks_ready} 块` : ""}`;
    }
    if (ev.reasoning_tail && reasoningTail) {
      reasoningTail.textContent = ev.reasoning_tail;
      reasoningTail.classList.remove("hidden");
    }

    const p = ev.partial;
    if (p && typeof p === "object") {
      if (p.title && titleEl) titleEl.textContent = p.title;
      if (p.subtitle && subEl) subEl.textContent = p.subtitle;
      if (p.badge && badgeEl) badgeEl.textContent = p.badge;
      if (p.source && sourceEl) sourceEl.textContent = p.source;
      setToneVisuals(p.tone || "info");

      const blocks = Array.isArray(p.blocks) ? p.blocks : [];
      if (blocks.length > 0 && blocksHost) {
        loadingCard?.classList.add("hidden");
        streamBar?.classList.remove("hidden");
        if (streamBarText) streamBarText.textContent = ev.status_text || "SSE 逐块渲染瞬态积木中...";
        if (streamBarStats) streamBarStats.textContent = `${ev.bytes_received || 0} B · ${blocks.length} 块`;

        for (let i = streamedBlockCount; i < blocks.length; ++i) {
          const el = buildBlockElement(blocks[i]);
          if (el) {
            el.classList.add("surface-block-enter");
            blocksHost.appendChild(el);
          }
        }
        streamedBlockCount = blocks.length;
      }
      if (Array.isArray(p.actions) && p.actions.length > 0) {
        renderActions(p.actions);
      }
    }
  };

  window.__spinelSurfaceFeedback = (ok, msg) => {
    loadingCard?.classList.add("hidden");
    streamBar?.classList.add("hidden");
    streamPill?.classList.add("hidden");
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
    streamBar?.classList.add("hidden");
    streamPill?.classList.add("hidden");
    undoBar?.classList.add("hidden");
    document.getElementById("surface-feedback")?.classList.add("hidden");

    if (titleEl) titleEl.textContent = spec.title || "Spinel AI 瞬态界面";
    if (subEl) subEl.textContent = spec.subtitle || "按需编译生成 · 确认或关闭后立即销毁";
    if (badgeEl) badgeEl.textContent = spec.badge || "SURFACE";
    if (sourceEl) sourceEl.textContent = spec.source || "SpinelOS";
    setToneVisuals(spec.tone || "info");

    if (blocksHost) {
      const blocks = Array.isArray(spec.blocks) ? spec.blocks : [];
      // Re-render final validated blocks cleanly (animating any blocks not yet shown during SSE).
      blocksHost.textContent = "";
      blocks.forEach((b, idx) => {
        const el = buildBlockElement(b);
        if (el) {
          if (idx >= streamedBlockCount) el.classList.add("surface-block-enter");
          blocksHost.appendChild(el);
        }
      });
      streamedBlockCount = blocks.length;
    }

    renderActions(spec.actions);
    refineWrap?.classList.remove("hidden");
  };

  function submitRefine() {
    const text = (refineInput?.value || "").trim();
    if (!text) return;
    const baseCtx = activeSpec && activeSpec.title ? `基于卡片「${activeSpec.title}」继续处理: ` : "";
    refineInput.value = "";
    sendCommand(`intent:ask:${baseCtx}${text}`);
  }

  document.getElementById("btn-surface-close")?.addEventListener("click", () => {
    submitSurface("cancel", "", true);
  });
  document.getElementById("btn-surface-batch-undo")?.addEventListener("click", () => {
    sendCommand(`batch:undo:${activeUndoId}`);
    undoBar?.classList.add("hidden");
  });
  document.getElementById("btn-surface-refine")?.addEventListener("click", submitRefine);
  refineInput?.addEventListener("keydown", (ev) => {
    if (ev.key === "Enter") {
      ev.preventDefault();
      submitRefine();
    }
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
