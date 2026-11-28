#pragma once

// Standard GTK caption controls only. Application-owned toolbars and HTML are
// intentionally outside this selector scope. The same rules work with GTK3,
// GTK4 windowcontrols and Chromium's synthetic .titlebutton style contexts.
inline constexpr char spinel_window_controls_css[] = R"SPINELCSS(
button.titlebutton.close,
button.titlebutton.minimize,
button.titlebutton.maximize,
windowcontrols button.close,
windowcontrols button.minimize,
windowcontrols button.maximize {
  min-width: 24px;
  min-height: 24px;
  padding: 0;
  margin: 0 4px;
  border: none;
  border-radius: 999px;
  background-color: transparent;
  background-size: auto;
  background-position: center;
  background-repeat: no-repeat;
  box-shadow: none;
  color: transparent;
}
button.titlebutton.close,
windowcontrols button.close {
  background-image: radial-gradient(circle, #ff5f57 7px, rgba(255, 95, 87, 0) 8px);
}
button.titlebutton.minimize,
windowcontrols button.minimize {
  background-image: radial-gradient(circle, #febc2e 7px, rgba(254, 188, 46, 0) 8px);
}
button.titlebutton.maximize,
windowcontrols button.maximize {
  background-image: radial-gradient(circle, #28c840 7px, rgba(40, 200, 64, 0) 8px);
}
button.titlebutton.close image,
button.titlebutton.minimize image,
button.titlebutton.maximize image,
windowcontrols button.close image,
windowcontrols button.minimize image,
windowcontrols button.maximize image {
  min-width: 16px;
  min-height: 16px;
  padding: 0;
  margin: 0;
  border: none;
  background: transparent;
  box-shadow: none;
  color: transparent;
}
button.titlebutton.close:hover,
button.titlebutton.close:hover image,
button.titlebutton.close:focus,
button.titlebutton.close:focus image,
windowcontrols button.close:focus,
windowcontrols button.close:focus image,
windowcontrols button.close:hover,
windowcontrols button.close:hover image { color: #4d0000; }
button.titlebutton.minimize:hover,
button.titlebutton.minimize:hover image,
button.titlebutton.minimize:focus,
button.titlebutton.minimize:focus image,
windowcontrols button.minimize:focus,
windowcontrols button.minimize:focus image,
windowcontrols button.minimize:hover,
windowcontrols button.minimize:hover image { color: #5c3d00; }
button.titlebutton.maximize:hover,
button.titlebutton.maximize:hover image,
button.titlebutton.maximize:focus,
button.titlebutton.maximize:focus image,
windowcontrols button.maximize:focus,
windowcontrols button.maximize:focus image,
windowcontrols button.maximize:hover,
windowcontrols button.maximize:hover image { color: #004d0f; }
button.titlebutton.close:backdrop,
button.titlebutton.minimize:backdrop,
button.titlebutton.maximize:backdrop,
windowcontrols button.close:backdrop,
windowcontrols button.minimize:backdrop,
windowcontrols button.maximize:backdrop { opacity: 0.6; }
)SPINELCSS";
