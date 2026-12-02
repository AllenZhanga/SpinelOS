(() => {
  const UI = window.SpinelUI;
  const { state, sendCommand, showFeedback, createIconButton, bindModalDismiss } = UI;
  const { formatTempBytes, filterAndSortProcs, buildKvCommand } = UI.helpers;

  /* ---------------- Process Monitor, Hardware Inspector & Memory Cleanup ---------------- */
  const memoryCleanupButton = document.getElementById("btn-clear-memory");
  const cpuChip = document.getElementById("procs-cpu-chip");
  const memChip = document.getElementById("procs-mem-chip");
  const cpuDrawer = document.getElementById("monitor-cpu-drawer");
  const memDrawer = document.getElementById("monitor-mem-drawer");

  let lastProcPayload = null;
  let procSortBy = "cpu";
  let openDrawer = null; // "cpu" | "mem" | null
  let memoryCleanupRequested = false;
  let memoryCleanupStartTimer = 0;

  function fmtMb(mb) {
    const val = Number(mb) || 0;
    if (val >= 1024) return `${(val / 1024).toFixed(2)} GiB`;
    return `${val} MiB`;
  }

  function syncDrawerVisibility() {
    cpuDrawer?.classList.toggle("hidden", openDrawer !== "cpu");
    memDrawer?.classList.toggle("hidden", openDrawer !== "mem");
    cpuChip?.classList.toggle("active", openDrawer === "cpu");
    memChip?.classList.toggle("active", openDrawer === "mem");
    cpuChip?.setAttribute("aria-expanded", String(openDrawer === "cpu"));
    memChip?.setAttribute("aria-expanded", String(openDrawer === "mem"));
    if (lastProcPayload) {
      if (openDrawer === "cpu") renderCpuDetail(lastProcPayload.cpu_detail);
      if (openDrawer === "mem") renderMemDetail(lastProcPayload.mem_detail, lastProcPayload.tmpfs_bytes);
    }
  }

  function renderCpuDetail(cd) {
    if (!cd || !cpuDrawer) return;
    const setText = (id, text) => {
      const el = document.getElementById(id);
      if (el) el.textContent = text;
    };
    setText("cpu-det-model", cd.model || "未知处理器");
    const gov = cd.governor ? ` · 调度 ${cd.governor}` : "";
    setText("cpu-det-topo", `${cd.physical_cores || "--"} 物理核心 · ${cd.logical_cores || "--"} 逻辑线程${gov}`);
    const tempEl = document.getElementById("cpu-det-temp");
    if (tempEl) {
      if (Number.isFinite(cd.temp_c)) {
        tempEl.textContent = `封装温度: ${cd.temp_c.toFixed(1)}°C`;
        tempEl.classList.remove("hidden");
      } else {
        tempEl.textContent = "温度: 不可用";
      }
    }
    const maxTxt = cd.max_mhz ? ` / 最高 ${cd.max_mhz} MHz` : "";
    setText("cpu-det-freq", `平均 ${cd.avg_mhz || "--"} MHz${maxTxt}`);
    setText("cpu-det-l1d", cd.cache_l1d || "--");
    setText("cpu-det-l1i", cd.cache_l1i || "--");
    setText("cpu-det-l2", cd.cache_l2 || "--");
    setText("cpu-det-l3", cd.cache_l3 || "--");

    const tempsEl = document.getElementById("cpu-det-core-temps");
    if (tempsEl) {
      tempsEl.innerHTML = "";
      (Array.isArray(cd.core_temps) ? cd.core_temps : []).forEach((t) => {
        const pill = document.createElement("span");
        pill.className = "cpu-temp-pill";
        pill.textContent = `${t.label}: ${Number(t.temp_c).toFixed(0)}°C`;
        tempsEl.appendChild(pill);
      });
    }

    const coresEl = document.getElementById("monitor-cpu-cores");
    if (coresEl) {
      coresEl.innerHTML = "";
      (Array.isArray(cd.cores) ? cd.cores : []).forEach((c) => {
        const pct = Math.max(0, Math.min(100, Number(c.pct) || 0));
        const card = document.createElement("div");
        card.className = "cpu-core-card";
        const top = document.createElement("div");
        top.className = "cpu-core-top";
        const lbl = document.createElement("span");
        lbl.textContent = `CPU ${c.id}`;
        const val = document.createElement("strong");
        val.textContent = `${pct.toFixed(0)}%`;
        top.append(lbl, val);

        const track = document.createElement("div");
        track.className = "cpu-core-track";
        const fill = document.createElement("div");
        fill.className = "cpu-core-fill" + (pct >= 90 ? " peak" : (pct >= 70 ? " high" : ""));
        fill.style.width = `${pct.toFixed(1)}%`;
        track.appendChild(fill);

        const mhz = document.createElement("div");
        mhz.className = "cpu-core-mhz";
        mhz.textContent = c.mhz ? `${c.mhz} MHz` : "-- MHz";

        card.append(top, track, mhz);
        coresEl.appendChild(card);
      });
    }
  }

  function renderMemDetail(md, tmpfsBytes) {
    if (!md || !memDrawer) return;
    const total = Math.max(1, Number(md.total_mb) || 1);
    const cacheTotal = (Number(md.buffers_mb) || 0) + (Number(md.cached_mb) || 0) + (Number(md.reclaimable_mb) || 0);
    const anonPct = Math.min(100, ((Number(md.anon_mb) || 0) / total) * 100);
    const cachePct = Math.min(Math.max(0, 100 - anonPct), (cacheTotal / total) * 100);
    const dirtyPct = Math.min(Math.max(0, 100 - anonPct - cachePct), ((Number(md.dirty_mb) || 0) / total) * 100);

    const setWidth = (id, pct) => {
      const el = document.getElementById(id);
      if (el) el.style.width = `${pct.toFixed(1)}%`;
    };
    setWidth("mem-seg-anon", anonPct);
    setWidth("mem-seg-cache", cachePct);
    setWidth("mem-seg-dirty", dirtyPct);

    const grid = document.getElementById("monitor-mem-grid");
    if (!grid) return;
    grid.innerHTML = "";
    const items = [
      { k: "物理内存总量", v: fmtMb(md.total_mb) },
      { k: "进程实际占用 (Anon)", v: fmtMb(md.anon_mb) },
      { k: "可回收内核缓存 (Page/Slab)", v: fmtMb(cacheTotal) },
      { k: "当前立即可用 (Available)", v: fmtMb(md.available_mb) },
      { k: "完全空闲页 (MemFree)", v: fmtMb(md.free_mb) },
      { k: "待回写脏页 (Dirty)", v: fmtMb(md.dirty_mb) },
      { k: "共享内存与 tmpfs", v: Number.isFinite(tmpfsBytes) ? `${fmtMb(md.shmem_mb)} (/tmp ${formatTempBytes(tmpfsBytes)})` : fmtMb(md.shmem_mb) },
      { k: "交换空间 (Swap)", v: md.swap_total_mb > 0 ? `${fmtMb(md.swap_used_mb)} / ${fmtMb(md.swap_total_mb)}` : "未启用" }
    ];
    items.forEach((it) => {
      const card = document.createElement("div");
      card.className = "mem-stat-card";
      const sp = document.createElement("span");
      sp.textContent = it.k;
      const st = document.createElement("strong");
      st.textContent = it.v;
      card.append(sp, st);
      grid.appendChild(card);
    });
  }

  function renderProcessList() {
    const listEl = document.getElementById("procs-list");
    if (!listEl || !lastProcPayload) return;

    const tmpfsChip = document.getElementById("procs-tmpfs-chip");
    const cntChip = document.getElementById("procs-cnt-chip");
    const tempSuffix = Number.isFinite(lastProcPayload.cpu_detail?.temp_c)
      ? ` · ${lastProcPayload.cpu_detail.temp_c.toFixed(0)}°C`
      : "";
    if (cpuChip) cpuChip.textContent = `CPU: ${lastProcPayload.cpu_pct ?? "--"}%${tempSuffix} ▾`;
    if (memChip) memChip.textContent = `内存: ${lastProcPayload.mem || "--"} ▾`;

    const tmpfsBytes = lastProcPayload.tmpfs_bytes;
    const hasTmpfs = Number.isFinite(tmpfsBytes);
    if (tmpfsChip) {
      tmpfsChip.classList.toggle("hidden", !hasTmpfs);
      if (hasTmpfs) tmpfsChip.textContent = `/tmp：${formatTempBytes(tmpfsBytes)}`;
    }
    if (memoryCleanupButton) {
      memoryCleanupButton.classList.toggle("hidden", typeof lastProcPayload.memory_cleanup_running !== "boolean");
      memoryCleanupButton.disabled = memoryCleanupRequested || Boolean(lastProcPayload.memory_cleanup_running);
    }
    if (cntChip) cntChip.textContent = `进程: ${lastProcPayload.total_procs ?? "--"}`;

    if (openDrawer === "cpu") renderCpuDetail(lastProcPayload.cpu_detail);
    if (openDrawer === "mem") renderMemDetail(lastProcPayload.mem_detail, tmpfsBytes);

    const query = document.getElementById("procs-search-input")?.value || "";
    const procs = filterAndSortProcs(lastProcPayload.procs, query, procSortBy);

    listEl.innerHTML = "";
    if (procs.length === 0) {
      listEl.innerHTML = '<div class="disk-empty">没有匹配的运行中进程</div>';
      return;
    }

    procs.forEach((p) => {
      const row = document.createElement("div");
      row.className = "proc-row";

      const nameCell = document.createElement("div");
      nameCell.className = "proc-name-cell";
      const st = document.createElement("strong");
      st.textContent = p.name + (p.is_core ? " (系统核心)" : "");
      const sm = document.createElement("small");
      sm.textContent = p.cmd || p.name;
      nameCell.append(st, sm);

      const pidCol = document.createElement("span");
      pidCol.className = "proc-col-num";
      pidCol.textContent = String(p.pid);

      const cpuCol = document.createElement("span");
      cpuCol.className = "proc-col-num";
      cpuCol.textContent = `${Number(p.cpu || 0).toFixed(1)}%`;

      const memCol = document.createElement("span");
      memCol.className = "proc-col-num";
      memCol.textContent = `${p.mem_mb} MB`;

      const actCol = document.createElement("div");
      actCol.className = "proc-col-act";
      if (!p.is_core && p.own) {
        const endBtn = createIconButton({
          icon: "stop-circle",
          title: `温和结束 ${p.name} (SIGTERM, PID ${p.pid})`,
          className: "btn small icon-btn",
          cmd: `procs:kill:${p.pid}`
        });
        const killBtn = createIconButton({
          icon: "kill",
          title: `强制终止 ${p.name} (SIGKILL, PID ${p.pid})`,
          className: "btn small danger icon-btn",
          cmd: `procs:force:${p.pid}`
        });
        actCol.append(endBtn, killBtn);
      } else {
        const tag = document.createElement("span");
        tag.className = "muted-hint";
        tag.textContent = p.is_core ? "受保护" : "系统级";
        actCol.appendChild(tag);
      }

      row.append(nameCell, pidCol, cpuCol, memCol, actCol);
      listEl.appendChild(row);
    });
  }

  cpuChip?.addEventListener("click", () => {
    openDrawer = openDrawer === "cpu" ? null : "cpu";
    syncDrawerVisibility();
  });
  memChip?.addEventListener("click", () => {
    openDrawer = openDrawer === "mem" ? null : "mem";
    syncDrawerVisibility();
  });
  document.getElementById("btn-close-cpu-drawer")?.addEventListener("click", () => {
    openDrawer = null;
    syncDrawerVisibility();
  });
  document.getElementById("btn-close-mem-drawer")?.addEventListener("click", () => {
    openDrawer = null;
    syncDrawerVisibility();
  });

  window.__spinelProcessList = (data) => {
    lastProcPayload = data;
    renderProcessList();
  };
  window.__spinelProcsFeedback = (ok, msg) => showFeedback("procs-feedback", msg || "", !ok);

  function startMemoryCleanup(payloadKv = { mode: "auto" }) {
    memoryCleanupRequested = true;
    if (memoryCleanupButton) memoryCleanupButton.disabled = true;
    showFeedback("procs-feedback", payloadKv.mode === "deep" ? "正在同步脏页并释放内核页缓存…" : "正在清理内存与缓存…");
    clearTimeout(memoryCleanupStartTimer);
    memoryCleanupStartTimer = setTimeout(() => {
      memoryCleanupRequested = false;
      if (memoryCleanupButton) memoryCleanupButton.disabled = Boolean(lastProcPayload?.memory_cleanup_running);
      if (memoryCleanupButton && !memoryCleanupButton.disabled) {
        showFeedback("procs-feedback", "未收到清理结果，请重试。", true);
      }
    }, 10000);
    sendCommand(buildKvCommand("monitor:memory-clean", payloadKv));
  }

  memoryCleanupButton?.addEventListener("click", () => startMemoryCleanup({ mode: "auto" }));
  document.getElementById("btn-drawer-deep-clean")?.addEventListener("click", () => {
    if (lastProcPayload?.sudo_nopass) {
      startMemoryCleanup({ mode: "deep" });
    } else {
      window.__spinelMemoryCleanupNeedAuth();
    }
  });

  function closeMemModal() {
    document.getElementById("monitor-mem-modal")?.classList.add("hidden");
  }
  bindModalDismiss("monitor-mem-modal", "btn-mem-modal-cancel", closeMemModal);

  window.__spinelMemoryCleanupNeedAuth = () => {
    clearTimeout(memoryCleanupStartTimer);
    memoryCleanupRequested = false;
    if (memoryCleanupButton) memoryCleanupButton.disabled = false;
    const modal = document.getElementById("monitor-mem-modal");
    const inp = document.getElementById("monitor-mem-pass-input");
    if (inp) inp.value = "";
    modal?.classList.remove("hidden");
    inp?.focus();
    showFeedback("procs-feedback", "需要管理员权限才能释放内核页缓存，也可选择免密轻量清理。");
  };

  document.getElementById("btn-mem-modal-quick")?.addEventListener("click", () => {
    closeMemModal();
    startMemoryCleanup({ mode: "quick" });
  });
  document.getElementById("btn-mem-modal-deep")?.addEventListener("click", () => {
    const pass = document.getElementById("monitor-mem-pass-input")?.value || "";
    if (!pass) {
      document.getElementById("monitor-mem-pass-input")?.focus();
      return;
    }
    closeMemModal();
    startMemoryCleanup({ mode: "deep", password: pass });
  });
  document.getElementById("monitor-mem-pass-input")?.addEventListener("keydown", (ev) => {
    if (ev.key === "Enter") {
      ev.preventDefault();
      document.getElementById("btn-mem-modal-deep")?.click();
    }
  });

  window.__spinelMemoryCleanupResult = (res) => {
    clearTimeout(memoryCleanupStartTimer);
    memoryCleanupRequested = false;
    if (lastProcPayload) lastProcPayload.memory_cleanup_running = false;
    if (memoryCleanupButton) memoryCleanupButton.disabled = false;
    if (!res) return;

    const parts = [];
    let isErr = false;
    if (res.kernel_attempted) {
      if (res.kernel_dropped) {
        parts.push(`已释放内核页缓存 ${fmtMb(res.cache_freed_mb)}（空闲内存增加 ${Math.max(0, Number(res.free_gained_mb) || 0)} MiB${res.dirty_flushed_mb > 0 ? `，回写脏页 ${res.dirty_flushed_mb} MiB` : ""}）。`);
      } else {
        isErr = true;
        parts.push((res.kernel_error || "内核页缓存释放失败。") + " ");
      }
    }
    if (res.cache_cleared) parts.push("已清理界面缓存");
    if (res.heap_released) parts.push("并归还空闲堆内存");
    if (res.directories > 0) parts.push(`，清理 ${res.directories} 个临时目录`);
    if (res.tmpfs_bytes > 0 && res.directories > 0) parts.push(`（/tmp 释放 ${formatTempBytes(res.tmpfs_bytes)}）`);
    parts.push("。");
    if (res.anon_mb > 0 && res.kernel_dropped) {
      parts.push(`当前活跃应用占用的匿名内存为 ${fmtMb(res.anon_mb)}（需关闭对应程序方可回收）。`);
    } else if (!res.kernel_attempted) {
      parts.push("如需回收内核缓存，请点击内存标签选择「释放内核缓存」。");
    }
    if (res.incomplete) isErr = true;

    showFeedback("procs-feedback", parts.join(""), isErr);
    sendCommand("monitor:procs-get");
  };

  window.__spinelMemoryCleanup = (directories, bytes, incomplete, cacheCleared, heapReleased) => {
    window.__spinelMemoryCleanupResult({
      mode: "quick",
      kernel_attempted: false,
      directories,
      tmpfs_bytes: bytes,
      incomplete,
      cache_cleared: cacheCleared,
      heap_released: heapReleased
    });
  };

  document.getElementById("procs-search-input")?.addEventListener("input", renderProcessList);
  document.querySelectorAll("[data-proc-sort]").forEach((btn) => {
    btn.addEventListener("click", (ev) => {
      ev.stopPropagation();
      procSortBy = btn.getAttribute("data-proc-sort") || "cpu";
      document.querySelectorAll("[data-proc-sort]").forEach((b) => {
        b.classList.toggle("active", b === btn);
      });
      renderProcessList();
    });
  });

  /* ---------------- System Logs & Spinel Doctor ---------------- */
  window.__spinelLogsData = (data) => {
    if (!data) return;
    if (data.source) state.activeLogSource = data.source;
    document.querySelectorAll("#logs-source-tabs .pill-btn").forEach((b) => {
      const cmd = b.getAttribute("data-cmd") || "";
      b.classList.toggle("active", cmd === `monitor:logs:${state.activeLogSource}` || cmd === `settings:logs:${state.activeLogSource}`);
    });
    const clrBtn = document.getElementById("btn-logs-clear");
    if (clrBtn) {
      clrBtn.textContent = state.activeLogSource === "mcp" ? "清空审计日志" : "清空应用日志";
    }
    const box = document.getElementById("sys-logs-box");
    if (box) {
      box.textContent = data.text || "(暂无日志内容)";
      box.scrollTop = box.scrollHeight;
    }
  };

  window.__spinelDoctorData = (data) => {
    if (!data) return;
    const chip = document.getElementById("doc-summary-chip");
    if (chip) {
      const ok = Number(data.ok_count || 0);
      const warn = Number(data.warn_count || 0);
      const fail = Number(data.fail_count || 0);
      chip.textContent = fail > 0 ? `${ok} 正常 · ${warn} 提示 · ${fail} 异常` : (warn > 0 ? `${ok} 正常 · ${warn} 提示` : `${ok} 项全部健康`);
    }
    const grid = document.getElementById("doc-check-grid");
    if (!grid) return;
    grid.innerHTML = "";
    (Array.isArray(data.checks) ? data.checks : []).forEach((c) => {
      const row = document.createElement("div");
      row.className = "doctor-card";
      const top = document.createElement("div");
      top.className = "doctor-card-head";
      const name = document.createElement("strong");
      name.textContent = c.name || c.id;
      const badge = document.createElement("span");
      badge.className = `doc-badge doc-${c.status || "warn"}`;
      badge.textContent = c.status === "ok" ? "正常" : (c.status === "fail" ? "异常" : "提示");
      top.append(name, badge);

      const det = document.createElement("div");
      det.className = "muted-hint";
      det.textContent = c.detail || "";
      row.append(top, det);

      if (c.fix_hint) {
        const hint = document.createElement("div");
        hint.className = "doctor-hint";
        hint.textContent = `建议：${c.fix_hint}`;
        row.appendChild(hint);
      }
      grid.appendChild(row);
    });
  };

  window.__spinelDoctorExported = (ok, path) => {
    showFeedback("doc-feedback", ok ? `已导出脱敏诊断报告到桌面：${path}（已自动隐藏用户目录、密码与代理凭据）` : "导出诊断报告失败", !ok);
  };

  document.getElementById("btn-logs-refresh")?.addEventListener("click", () => {
    sendCommand(`monitor:logs:${state.activeLogSource}`);
  });
  document.getElementById("btn-logs-clear")?.addEventListener("click", () => {
    sendCommand(`monitor:logs-clear:${state.activeLogSource}`);
  });
  document.getElementById("btn-logs-copy")?.addEventListener("click", () => {
    const text = document.getElementById("sys-logs-box")?.textContent || "";
    const btn = document.getElementById("btn-logs-copy");
    navigator.clipboard?.writeText(text).then(() => {
      if (btn) {
        btn.textContent = "已复制!";
        setTimeout(() => { btn.textContent = "复制全部"; }, 1400);
      }
    }).catch(() => {});
  });
})();
