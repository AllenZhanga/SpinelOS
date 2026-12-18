(() => {
  const UI = window.SpinelUI;
  if (!UI || UI.mode !== "drop") return;
  const { sendCommand, showFeedback, formatBytes } = UI;

  const statusChip = document.getElementById("drop-status-chip");
  const toggleBtn = document.getElementById("btn-drop-toggle");
  const qrBox = document.getElementById("drop-qr-box");
  const urlCode = document.getElementById("drop-url-text");
  const ipSelect = document.getElementById("drop-ip-select");
  const copyUrlBtn = document.getElementById("btn-drop-copy-url");
  const textInput = document.getElementById("drop-text-input");
  const sendTextBtn = document.getElementById("btn-drop-send-text");
  const msgList = document.getElementById("drop-msg-list");
  const sharedList = document.getElementById("drop-shared-list");
  const saveDirEl = document.getElementById("drop-save-dir");
  const activeUploadsEl = document.getElementById("drop-active-uploads");
  const receivedList = document.getElementById("drop-received-list");

  let lastQrSvg = "";
  let currentUrl = "";

  function renderQrSvg(svgStr) {
    if (!qrBox || svgStr === lastQrSvg) return;
    lastQrSvg = svgStr || "";
    qrBox.innerHTML = "";
    if (!lastQrSvg) {
      const hint = document.createElement("span");
      hint.className = "muted-hint";
      hint.textContent = "服务已停止或未检测到局域网";
      qrBox.appendChild(hint);
      return;
    }
    const parsed = new DOMParser().parseFromString(lastQrSvg, "image/svg+xml");
    const svgNode = parsed?.documentElement;
    if (svgNode && svgNode.nodeName.toLowerCase() === "svg") {
      qrBox.appendChild(document.importNode(svgNode, true));
    }
  }

  function renderIpSelect(lanIps, selectedIp) {
    if (!ipSelect) return;
    const list = Array.isArray(lanIps) ? lanIps : [];
    ipSelect.classList.toggle("hidden", list.length <= 1);
    const sig = list.map((a) => `${a.ip}:${a.iface}`).join("|");
    if (ipSelect.dataset.sig !== sig) {
      ipSelect.dataset.sig = sig;
      ipSelect.innerHTML = "";
      list.forEach((a) => {
        const opt = document.createElement("option");
        opt.value = a.ip;
        const kindTxt = a.kind === "wifi" ? "Wi-Fi" : (a.kind === "ethernet" ? "有线" : "虚拟");
        opt.textContent = `${a.ip} (${a.iface} · ${kindTxt})`;
        ipSelect.appendChild(opt);
      });
    }
    if (selectedIp) ipSelect.value = selectedIp;
  }

  function renderDropState(data) {
    if (!data) return;
    const running = Boolean(data.running);
    currentUrl = data.url || "";

    if (statusChip) {
      statusChip.textContent = running ? `服务运行中 · 端口 ${data.port}` : "服务已停止";
      statusChip.classList.toggle("ok", running);
    }
    if (toggleBtn) toggleBtn.textContent = running ? "停止服务" : "启动服务";
    if (urlCode) urlCode.textContent = running ? (currentUrl || "正在获取局域网地址...") : "服务已暂停";
    if (copyUrlBtn) copyUrlBtn.disabled = !running || !currentUrl;

    renderQrSvg(running ? (data.qr_svg || "") : "");
    renderIpSelect(data.lan_ips, data.selected_ip);

    if (saveDirEl && data.save_dir) {
      saveDirEl.textContent = data.save_dir;
      saveDirEl.title = data.save_dir;
    }

    if (data.last_error) {
      showFeedback("drop-feedback", data.last_error, true);
    }

    // Active uploads
    const uploads = Array.isArray(data.active_uploads) ? data.active_uploads : [];
    if (activeUploadsEl) {
      activeUploadsEl.classList.toggle("hidden", uploads.length === 0);
      activeUploadsEl.innerHTML = "";
      uploads.forEach((u) => {
        const row = document.createElement("div");
        row.className = "drop-file-row";
        const meta = document.createElement("div");
        meta.className = "drop-file-meta";
        const nm = document.createElement("strong");
        nm.textContent = `正在接收: ${u.name}`;
        const pct = u.total_bytes > 0 ? Math.min(100, Math.round((u.received_bytes / u.total_bytes) * 100)) : 0;
        const sub = document.createElement("small");
        sub.textContent = `${pct}% · ${formatBytes(u.received_bytes)} / ${formatBytes(u.total_bytes)}`;
        const track = document.createElement("div");
        track.className = "drop-prog-track";
        const bar = document.createElement("div");
        bar.className = "drop-prog-bar";
        bar.style.width = `${pct}%`;
        track.appendChild(bar);
        meta.append(nm, sub, track);
        row.appendChild(meta);
        activeUploadsEl.appendChild(row);
      });
    }

    // Shared files (PC -> Phone)
    if (sharedList) {
      const shared = Array.isArray(data.shared_files) ? data.shared_files : [];
      sharedList.innerHTML = "";
      if (shared.length === 0) {
        const empty = document.createElement("div");
        empty.className = "muted-hint";
        empty.textContent = "点击「添加文件」或在 Spinel Files 右键文件选「发送到手机…」，手机端即可直接下载。";
        sharedList.appendChild(empty);
      } else {
        shared.forEach((f) => {
          const row = document.createElement("div");
          row.className = "drop-file-row";
          const meta = document.createElement("div");
          meta.className = "drop-file-meta";
          const nm = document.createElement("strong");
          nm.textContent = f.name || "--";
          const sub = document.createElement("small");
          sub.textContent = `${formatBytes(f.size)}${f.is_image ? " · 图片" : ""}`;
          meta.append(nm, sub);
          const rm = document.createElement("button");
          rm.type = "button";
          rm.className = "btn small ghost";
          rm.textContent = "移除";
          rm.addEventListener("click", () => sendCommand(`drop:remove-shared:${f.id}`));
          row.append(meta, rm);
          sharedList.appendChild(row);
        });
      }
    }

    // Received files (Phone -> PC)
    if (receivedList) {
      const recv = Array.isArray(data.received_files) ? data.received_files : [];
      receivedList.innerHTML = "";
      if (recv.length === 0) {
        const empty = document.createElement("div");
        empty.className = "muted-hint";
        empty.textContent = "暂无收到的手机文件 · 手机网页选图或文件上传后会自动保存到接收目录";
        receivedList.appendChild(empty);
      } else {
        recv.slice().reverse().forEach((f) => {
          const row = document.createElement("div");
          row.className = "drop-file-row";
          const meta = document.createElement("div");
          meta.className = "drop-file-meta";
          const nm = document.createElement("strong");
          nm.textContent = f.name || "--";
          const tStr = f.received_at
            ? new Date(Number(f.received_at) * 1000).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" })
            : "";
          const sub = document.createElement("small");
          sub.textContent = `${formatBytes(f.size)}${tStr ? " · " + tStr : ""}`;
          meta.append(nm, sub);
          const openBtn = document.createElement("button");
          openBtn.type = "button";
          openBtn.className = "btn small";
          openBtn.textContent = "打开";
          openBtn.addEventListener("click", () => sendCommand(`drop:open-received:${f.id}`));
          row.append(meta, openBtn);
          receivedList.appendChild(row);
        });
      }
    }

    // Text messages
    if (msgList) {
      const msgs = Array.isArray(data.messages) ? data.messages : [];
      msgList.innerHTML = "";
      if (msgs.length === 0) {
        const empty = document.createElement("div");
        empty.className = "muted-hint";
        empty.textContent = "暂无互传文本（电脑发出的文字或手机发来的链接都会显示在此）";
        msgList.appendChild(empty);
      } else {
        msgs.slice().reverse().forEach((m) => {
          const row = document.createElement("div");
          row.className = "drop-msg-row";
          const body = document.createElement("div");
          body.className = "drop-msg-body";
          const badge = document.createElement("span");
          badge.className = "drop-msg-tag";
          badge.textContent = m.sender === "pc" ? "电脑" : "手机";
          const txt = document.createElement("span");
          txt.textContent = m.text || "";
          body.append(badge, txt);
          const cpBtn = document.createElement("button");
          cpBtn.type = "button";
          cpBtn.className = "btn small";
          cpBtn.textContent = "复制";
          cpBtn.addEventListener("click", () => sendCommand(`drop:copy-text:${m.id}`));
          row.append(body, cpBtn);
          msgList.appendChild(row);
        });
      }
    }
  }

  ipSelect?.addEventListener("change", () => {
    if (ipSelect.value) sendCommand(`drop:select-ip:${ipSelect.value}`);
  });

  copyUrlBtn?.addEventListener("click", () => {
    if (!currentUrl) return;
    if (navigator.clipboard?.writeText) {
      navigator.clipboard.writeText(currentUrl)
        .then(() => showFeedback("drop-feedback", "已复制手机快传链接"))
        .catch(() => showFeedback("drop-feedback", currentUrl));
    } else {
      showFeedback("drop-feedback", currentUrl);
    }
  });

  function submitPcText() {
    const val = (textInput?.value || "").trim();
    if (!val) return;
    sendCommand(`drop:send-text\ntext=${val}`);
    if (textInput) textInput.value = "";
  }
  sendTextBtn?.addEventListener("click", submitPcText);
  textInput?.addEventListener("keydown", (ev) => {
    if (ev.key === "Enter" && !ev.isComposing) {
      ev.preventDefault();
      submitPcText();
    }
  });

  window.__spinelDropState = renderDropState;
  window.__spinelDropFeedback = (ok, msg) => showFeedback("drop-feedback", msg || "", !ok);

  sendCommand("drop:state");
})();
