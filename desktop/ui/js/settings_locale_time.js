(() => {
  const UI = window.SpinelUI;
  const { sendCommand, showFeedback, setSwitchState, bindModalDismiss, syncSelectValue } = UI;
  const { buildKvCommand } = UI.helpers;

  const ntpSwitch = document.getElementById("btn-locale-ntp");
  const clock24Switch = document.getElementById("btn-locale-24h");
  const secondsSwitch = document.getElementById("btn-locale-seconds");
  const rtcSwitch = document.getElementById("btn-locale-rtc");
  const dtInput = document.getElementById("locale-datetime-input");
  const tzSearch = document.getElementById("locale-tz-search");
  const tzSelect = document.getElementById("locale-tz-select");
  const langSelect = document.getElementById("locale-lang-select");
  const manualRow = document.getElementById("locale-manual-time-row");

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
