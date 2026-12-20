(() => {
  const UI = window.SpinelUI;
  const { sendCommand, showFeedback, setSwitchState, bindModalDismiss, syncSelectValue } = UI;
  const { buildKvCommand } = UI.helpers;

  const ntpSwitch = document.getElementById("btn-locale-ntp");
  const ntpSyncBtn = document.getElementById("btn-locale-ntp-sync");
  const ntpCnPresetBtn = document.getElementById("btn-locale-ntp-cn-preset");
  const ntpSaveBtn = document.getElementById("btn-locale-ntp-save");
  const ntpPresetListEl = document.getElementById("locale-ntp-preset-list");
  const ntpCustomInput = document.getElementById("locale-ntp-custom-input");
  const ntpHintEl = document.getElementById("locale-ntp-hint");
  const ntpServerStatusEl = document.getElementById("locale-ntp-server-status");
  const clock24Switch = document.getElementById("btn-locale-24h");
  const secondsSwitch = document.getElementById("btn-locale-seconds");
  const rtcSwitch = document.getElementById("btn-locale-rtc");
  const dtInput = document.getElementById("locale-datetime-input");
  const tzSearch = document.getElementById("locale-tz-search");
  const tzSelect = document.getElementById("locale-tz-select");
  const langSelect = document.getElementById("locale-lang-select");
  const manualRow = document.getElementById("locale-manual-time-row");

  const RECOMMENDED_CN_NTP = [
    "ntp.aliyun.com",
    "ntp.tencent.com",
    "time.edu.cn",
    "203.107.6.88"
  ];

  let localeTabVisible = false;
  let clockTickTimer = null;
  let allTimezones = [];
  let currentTz = "Asia/Shanghai";
  let currentNtp = true;
  let currentUse24h = true;
  let currentShowSeconds = false;
  let currentLocalRtc = false;
  let baseEpochMs = 0;
  let basePerfMs = 0;
  let pendingAuthAction = null;
  let ntpPresets = [];
  let selectedNtpServers = new Set(RECOMMENDED_CN_NTP);
  let ntpServersInitialized = false;

  function parseCustomNtpTokens(raw) {
    return String(raw || "")
      .split(/[\s,;]+/)
      .map((s) => s.trim())
      .filter(Boolean);
  }

  function renderNtpPresetChips() {
    if (!ntpPresetListEl) return;
    ntpPresetListEl.textContent = "";
    ntpPresets.forEach((preset) => {
      const host = String(preset.host || "").trim();
      if (!host) return;
      const selected = selectedNtpServers.has(host);
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = `locale-ntp-chip${selected ? " is-selected" : ""}`;
      btn.setAttribute("aria-pressed", selected ? "true" : "false");
      btn.dataset.ntpHost = host;

      const check = document.createElement("span");
      check.className = "locale-ntp-chip-check";
      check.setAttribute("aria-hidden", "true");
      check.textContent = selected ? "✓" : "";

      const body = document.createElement("span");
      body.className = "locale-ntp-chip-body";

      const titleRow = document.createElement("span");
      titleRow.className = "locale-ntp-chip-title";
      const labelEl = document.createElement("strong");
      labelEl.textContent = preset.label || host;
      const tagEl = document.createElement("span");
      tagEl.className = "locale-ntp-chip-tag";
      tagEl.textContent = preset.region || "NTP";
      titleRow.appendChild(labelEl);
      titleRow.appendChild(tagEl);

      const hostEl = document.createElement("span");
      hostEl.className = "locale-ntp-chip-host";
      hostEl.textContent = host;

      body.appendChild(titleRow);
      body.appendChild(hostEl);
      btn.appendChild(check);
      btn.appendChild(body);

      btn.addEventListener("click", () => {
        if (selectedNtpServers.has(host)) {
          selectedNtpServers.delete(host);
        } else {
          selectedNtpServers.add(host);
        }
        renderNtpPresetChips();
      });

      ntpPresetListEl.appendChild(btn);
    });
  }

  function setNtpBusy(busy) {
    if (ntpSyncBtn) {
      ntpSyncBtn.disabled = busy;
      ntpSyncBtn.classList.toggle("is-busy", busy);
    }
    if (ntpSaveBtn) {
      ntpSaveBtn.disabled = busy;
      ntpSaveBtn.classList.toggle("is-busy", busy);
    }
  }

  function updateClockHero() {
    const timeEl = document.getElementById("locale-live-time");
    const dateEl = document.getElementById("locale-live-date");
    if (!timeEl || !dateEl || !baseEpochMs) return;

    const nowMs = baseEpochMs + Math.max(0, performance.now() - basePerfMs);
    const dt = new Date(nowMs);
    try {
      const timeFmt = new Intl.DateTimeFormat("zh-CN", {
        timeZone: currentTz,
        hour12: !currentUse24h,
        hour: "2-digit",
        minute: "2-digit",
        second: "2-digit"
      });
      const dateFmt = new Intl.DateTimeFormat("zh-CN", {
        timeZone: currentTz,
        year: "numeric",
        month: "long",
        day: "numeric",
        weekday: "long"
      });
      timeEl.textContent = timeFmt.format(dt);
      dateEl.textContent = dateFmt.format(dt);
    } catch {
      timeEl.textContent = dt.toTimeString().slice(0, 8);
      dateEl.textContent = dt.toLocaleDateString();
    }
  }

  function syncClockTimer() {
    if (clockTickTimer) {
      clearInterval(clockTickTimer);
      clockTickTimer = null;
    }
    if (localeTabVisible && baseEpochMs > 0) {
      updateClockHero();
      clockTickTimer = setInterval(updateClockHero, 1000);
    }
  }

  UI.hooks.localeTabChanged = (visible) => {
    localeTabVisible = Boolean(visible);
    if (localeTabVisible && !baseEpochMs) {
      baseEpochMs = Date.now();
      basePerfMs = performance.now();
    }
    syncClockTimer();
  };

  function populateTimezoneOptions(filterQuery = "") {
    if (!tzSelect) return;
    const q = String(filterQuery || "").trim().toLowerCase();
    const list = q
      ? allTimezones.filter((tz) => tz.toLowerCase().includes(q))
      : allTimezones;
    tzSelect.innerHTML = "";
    const capped = list.slice(0, 120);
    if (!capped.includes(currentTz) && allTimezones.includes(currentTz) && !q) {
      capped.unshift(currentTz);
    }
    capped.forEach((tz) => {
      const opt = document.createElement("option");
      opt.value = tz;
      opt.textContent = tz;
      tzSelect.appendChild(opt);
    });
    if (capped.length === 0) {
      const opt = document.createElement("option");
      opt.value = "";
      opt.textContent = "未找到匹配时区";
      tzSelect.appendChild(opt);
    } else if (capped.includes(currentTz)) {
      syncSelectValue(tzSelect, currentTz);
    }
  }

  function sendLocaleAction(cmd, kv) {
    pendingAuthAction = { cmd, kv };
    sendCommand(buildKvCommand(cmd, kv));
  }

  function closeLocalePassModal() {
    document.getElementById("locale-pass-modal")?.classList.add("hidden");
  }
  bindModalDismiss("locale-pass-modal", "btn-locale-pass-cancel", closeLocalePassModal);

  document.getElementById("btn-locale-pass-confirm")?.addEventListener("click", () => {
    const pass = document.getElementById("locale-pass-input")?.value || "";
    if (!pass || !pendingAuthAction) {
      document.getElementById("locale-pass-input")?.focus();
      return;
    }
    const act = pendingAuthAction;
    closeLocalePassModal();
    sendCommand(buildKvCommand(act.cmd, { ...act.kv, password: pass }));
  });
  document.getElementById("locale-pass-input")?.addEventListener("keydown", (ev) => {
    if (ev.key === "Enter") {
      ev.preventDefault();
      document.getElementById("btn-locale-pass-confirm")?.click();
    }
  });

  window.__spinelLocaleTimeState = (data) => {
    if (!data) return;
    currentTz = data.timezone || "Asia/Shanghai";
    currentNtp = Boolean(data.ntp);
    currentUse24h = data.use_24h !== false;
    currentShowSeconds = Boolean(data.show_seconds);
    currentLocalRtc = Boolean(data.local_rtc);
    if (Number.isFinite(data.epoch_ms)) {
      baseEpochMs = data.epoch_ms;
      basePerfMs = performance.now();
    }

    setSwitchState(ntpSwitch, currentNtp);
    setSwitchState(clock24Switch, currentUse24h);
    setSwitchState(secondsSwitch, currentShowSeconds);
    setSwitchState(rtcSwitch, currentLocalRtc);
    if (manualRow) manualRow.classList.toggle("is-ntp", currentNtp);

    const tzBadge = document.getElementById("locale-tz-badge");
    if (tzBadge) tzBadge.textContent = currentTz;
    const ntpBadge = document.getElementById("locale-ntp-badge");
    if (ntpBadge) {
      ntpBadge.textContent = !currentNtp ? "手动时间" : (data.ntp_sync ? "NTP 已同步" : "NTP 校时中");
      ntpBadge.classList.toggle("ok", Boolean(currentNtp && data.ntp_sync));
    }
    const langBadge = document.getElementById("locale-lang-badge");
    if (langBadge) langBadge.textContent = data.locale || "--";

    const activeServer = String(data.ntp_server_active || "").trim();
    const packetCount = Number.isFinite(data.ntp_packet_count) ? data.ntp_packet_count : 0;
    const isFakeIp = activeServer.includes("198.18.");
    if (ntpHintEl) {
      if (!currentNtp) {
        ntpHintEl.textContent = "已关闭自动校时，可手动设定日期时间";
      } else if (data.ntp_sync) {
        ntpHintEl.textContent = activeServer
          ? `已与 ${activeServer} 完成时间同步（数据包 ${packetCount}）`
          : "已通过 systemd-timesyncd 完成网络校时";
      } else if (isFakeIp) {
        ntpHintEl.textContent = `当前服务器解析为代理 Fake-IP（${activeServer}），建议切换国内服务器或勾选直连 IP 203.107.6.88`;
      } else if (activeServer) {
        ntpHintEl.textContent = `正在尝试连接 ${activeServer}（数据包 ${packetCount}）`;
      } else {
        ntpHintEl.textContent = "通过 systemd-timesyncd 自动同步网络标准时间";
      }
    }
    if (ntpServerStatusEl) {
      if (activeServer) {
        const stateText = data.ntp_sync ? "已同步" : (isFakeIp ? "Fake-IP 超时风险" : "未同步");
        ntpServerStatusEl.textContent = `当前源：${activeServer} · ${stateText}`;
      } else {
        ntpServerStatusEl.textContent = "支持同时勾选多个服务器（按顺序故障切换）";
      }
    }

    if (Array.isArray(data.ntp_presets)) {
      ntpPresets = data.ntp_presets;
    }
    if (Array.isArray(data.ntp_servers)) {
      const presetHostSet = new Set(ntpPresets.map((p) => String(p.host || "").trim()).filter(Boolean));
      const nextSelected = new Set();
      const customHosts = [];
      data.ntp_servers.forEach((rawHost) => {
        const h = String(rawHost || "").trim();
        if (!h) return;
        if (presetHostSet.has(h)) {
          nextSelected.add(h);
        } else {
          customHosts.push(h);
        }
      });
      if (!ntpServersInitialized || document.activeElement !== ntpCustomInput) {
        selectedNtpServers = nextSelected;
        if (ntpCustomInput && document.activeElement !== ntpCustomInput) {
          ntpCustomInput.value = customHosts.join(", ");
        }
        ntpServersInitialized = true;
      }
      renderNtpPresetChips();
    } else if (ntpPresets.length > 0 && !ntpServersInitialized) {
      renderNtpPresetChips();
    }

    setNtpBusy(false);

    if (dtInput && data.local_datetime && document.activeElement !== dtInput) {
      dtInput.value = String(data.local_datetime).replace(" ", "T");
    }

    document.querySelectorAll("[data-tz-preset]").forEach((btn) => {
      btn.classList.toggle("active", btn.getAttribute("data-tz-preset") === currentTz);
    });

    if (Array.isArray(data.timezones) && data.timezones.length > 0) {
      allTimezones = data.timezones;
      populateTimezoneOptions(tzSearch?.value || "");
    }

    if (langSelect && Array.isArray(data.locales)) {
      langSelect.innerHTML = "";
      data.locales.forEach((loc) => {
        const opt = document.createElement("option");
        opt.value = loc.code;
        opt.textContent = `${loc.label}${loc.installed ? " · 已安装" : " · 将自动生成"}`;
        langSelect.appendChild(opt);
      });
      if (data.locale) syncSelectValue(langSelect, data.locale);
    }

    syncClockTimer();
  };

  window.__spinelLocaleTimeFeedback = (ok, msg, needAuth) => {
    setNtpBusy(false);
    showFeedback("locale-feedback", msg || "", !ok);
    if (needAuth && pendingAuthAction) {
      const modal = document.getElementById("locale-pass-modal");
      const inp = document.getElementById("locale-pass-input");
      if (inp) inp.value = "";
      modal?.classList.remove("hidden");
      inp?.focus();
    } else if (ok) {
      pendingAuthAction = null;
    }
  };

  ntpSwitch?.addEventListener("click", () => {
    sendLocaleAction("settings:locale-set-ntp", { enabled: !currentNtp ? "1" : "0" });
  });
  ntpSyncBtn?.addEventListener("click", () => {
    setNtpBusy(true);
    sendLocaleAction("settings:locale-sync-ntp", {});
  });
  ntpCnPresetBtn?.addEventListener("click", () => {
    selectedNtpServers = new Set(RECOMMENDED_CN_NTP);
    renderNtpPresetChips();
  });
  ntpSaveBtn?.addEventListener("click", () => {
    const merged = [];
    const seen = new Set();
    const pushHost = (h) => {
      const t = String(h || "").trim();
      if (!t || seen.has(t)) return;
      seen.add(t);
      merged.push(t);
    };
    ntpPresets.forEach((p) => {
      if (selectedNtpServers.has(p.host)) pushHost(p.host);
    });
    selectedNtpServers.forEach(pushHost);
    parseCustomNtpTokens(ntpCustomInput?.value || "").forEach(pushHost);
    if (merged.length === 0) {
      showFeedback("locale-feedback", "请至少勾选或输入一个时间同步服务器。", true);
      return;
    }
    setNtpBusy(true);
    sendLocaleAction("settings:locale-set-ntp-servers", { servers: merged.join(",") });
  });
  clock24Switch?.addEventListener("click", () => {
    sendLocaleAction("settings:locale-set-clock", {
      use_24h: !currentUse24h ? "1" : "0",
      show_seconds: currentShowSeconds ? "1" : "0"
    });
  });
  secondsSwitch?.addEventListener("click", () => {
    sendLocaleAction("settings:locale-set-clock", {
      use_24h: currentUse24h ? "1" : "0",
      show_seconds: !currentShowSeconds ? "1" : "0"
    });
  });
  rtcSwitch?.addEventListener("click", () => {
    sendLocaleAction("settings:locale-set-rtc", { enabled: !currentLocalRtc ? "1" : "0" });
  });

  document.getElementById("btn-locale-time-apply")?.addEventListener("click", () => {
    const raw = (dtInput?.value || "").trim();
    if (!raw) {
      showFeedback("locale-feedback", "请选择有效的日期和时间。", true);
      return;
    }
    const normalized = raw.replace("T", " ");
    const fullDt = normalized.length === 16 ? `${normalized}:00` : normalized.slice(0, 19);
    sendLocaleAction("settings:locale-set-time", { datetime: fullDt });
  });

  tzSearch?.addEventListener("input", () => populateTimezoneOptions(tzSearch.value));
  document.querySelectorAll("[data-tz-preset]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const tz = btn.getAttribute("data-tz-preset") || "";
      if (tz) sendLocaleAction("settings:locale-set-tz", { timezone: tz });
    });
  });
  document.getElementById("btn-locale-tz-apply")?.addEventListener("click", () => {
    const tz = tzSelect?.value || "";
    if (tz) sendLocaleAction("settings:locale-set-tz", { timezone: tz });
  });
  document.getElementById("btn-locale-lang-apply")?.addEventListener("click", () => {
    const loc = langSelect?.value || "";
    if (loc) sendLocaleAction("settings:locale-set-lang", { locale: loc });
  });
})();
