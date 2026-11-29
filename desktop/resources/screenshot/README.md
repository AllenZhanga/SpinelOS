# Screenshot editor icons

Six SVGs from [Lucide](https://github.com/lucide-icons/lucide/tree/44bfe3f3ba0ec3667e1d282aa639e9f1c9bfb975/icons), commit `44bfe3f3ba0ec3667e1d282aa639e9f1c9bfb975`.

24 × 24 viewBox, 2 px stroke, round caps and joins. The upstream geometry is preserved; strokes are expanded into filled outlines with picosvg 0.23.0 (`SVG.fromstring(source.replace("currentColor", "#000000")).topicosvg().tostring()`). GTK’s symbolic renderer expects filled paths and recolors them for light, dark, selected and disabled states. Names use the `-symbolic.svg` suffix.

Conversion is a maintainer-only step. The resulting SVGs are checked in and compiled into GResource; ordinary builds do not need Python packages or access the network.

ISC license; Feather-derived icons also retain the MIT notice in `LICENSE`. Both notices are embedded in the editor and readable with `spinel-screenshot-editor --licenses`. No runtime downloads or new icon-theme package are required.
