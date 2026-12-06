(() => {
  let active = null;
  let closeTimer;
  let nextId = 0;

  function closeHelp() {
    clearTimeout(closeTimer);
    if (!active) return;
    active.popup.hidden = true;
    active.button.setAttribute("aria-expanded", "false");
    active = null;
  }

  function scheduleClose() {
    clearTimeout(closeTimer);
    closeTimer = setTimeout(closeHelp, 120);
  }

  function openHelp(item) {
    clearTimeout(closeTimer);
    if (active !== item) closeHelp();
    active = item;
    item.popup.hidden = false;
    item.button.setAttribute("aria-expanded", "true");
    const anchor = item.button.getBoundingClientRect();
    const box = item.popup.getBoundingClientRect();
    const viewport = document.documentElement;
    const style = getComputedStyle(item.popup);
    const margin = parseFloat(style.getPropertyValue("--help-viewport-margin"));
    const gap = parseFloat(style.getPropertyValue("--help-anchor-gap"));
    const left = Math.max(margin, Math.min(anchor.left, viewport.clientWidth - box.width - margin));
    const below = anchor.bottom + gap;
    const top = below + box.height <= viewport.clientHeight - margin
      ? below : Math.max(margin, anchor.top - box.height - gap);
    item.popup.style.left = `${left}px`;
    item.popup.style.top = `${top}px`;
  }

  function attachHelp(label, description) {
    const button = document.createElement("button");
    button.type = "button";
    button.className = "settings-help-button";
    button.setAttribute("aria-label", `${label.textContent.trim()}说明`);
    button.setAttribute("aria-expanded", "false");
    button.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><circle cx="12" cy="12" r="9"/><path d="M9.8 9a2.3 2.3 0 0 1 4.4 1c0 1.6-2.2 1.9-2.2 3.5"/><path d="M12 16.6h.01"/></svg>';
    const popup = document.createElement("div");
    popup.className = "settings-help-tooltip";
    popup.id = `settings-help-${++nextId}`;
    popup.setAttribute("role", "tooltip");
    popup.hidden = true;
    // Retain the original explanation, without duplicating business copy in JS.
    popup.textContent = description.textContent.trim();
    description.remove();
    button.setAttribute("aria-describedby", popup.id);
    if (label.matches("h3, h4")) {
      label.classList.add("settings-help-label");
      label.append(button);
    } else {
      const line = document.createElement("div");
      line.className = "settings-help-label";
      label.before(line);
      line.append(label, button);
    }
    // A body-level layer avoids clipping inside rounded, scrollable cards.
    document.body.append(popup);
    const item = { button, popup };
    button.addEventListener("mouseenter", () => openHelp(item));
    button.addEventListener("mouseleave", () => {
      if (document.activeElement !== button) scheduleClose();
    });
    button.addEventListener("focus", () => openHelp(item));
    button.addEventListener("blur", () => {
      if (!popup.matches(":hover")) scheduleClose();
    });
    // Pointer focus must not consume the first click as a second toggle.
    button.addEventListener("mousedown", event => event.preventDefault());
    button.addEventListener("click", event => {
      event.stopPropagation();
      if (active === item && event.detail === 0) closeHelp();
      else openHelp(item);
    });
    popup.addEventListener("mouseenter", () => clearTimeout(closeTimer));
    popup.addEventListener("mouseleave", () => {
      if (document.activeElement !== button) scheduleClose();
    });
  }

  function enhance(root = document) {
    const scopes = root.matches?.("[data-help-scope]") ? [root] : root.querySelectorAll("[data-help-scope]");
    for (const scope of scopes) {
      for (const description of scope.querySelectorAll(".perf-row-info > .muted-hint:not([id]):not([role]):not([data-help-inline])")) {
        const label = description.parentElement.querySelector(":scope > label, :scope > strong");
        if (label && description.textContent.trim()) attachHelp(label, description);
      }
      for (const description of scope.querySelectorAll(".perf-row-list > p.muted-hint:not([id]):not([role]):not([data-help-inline])")) {
        const heading = description.parentElement.previousElementSibling;
        const label = heading?.matches(".set-head") ? heading.querySelector("h3, h4") : null;
        if (label && description.textContent.trim()) attachHelp(label, description);
      }
    }
  }

  document.addEventListener("keydown", event => {
    if (event.key === "Escape" && active) {
      closeHelp();
      event.stopImmediatePropagation();
      event.preventDefault();
    }
  }, true);
  document.addEventListener("pointerdown", event => {
    if (active && !active.button.contains(event.target) && !active.popup.contains(event.target)) closeHelp();
  });
  document.addEventListener("scroll", event => {
    if (active && !active.popup.contains(event.target)) closeHelp();
  }, true);
  window.addEventListener("resize", closeHelp);
  window.addEventListener("blur", closeHelp);
  window.SpinelHelp = { enhance };
  if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", () => enhance(), { once: true });
  else enhance();
})();
