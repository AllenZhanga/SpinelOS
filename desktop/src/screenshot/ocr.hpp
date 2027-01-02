#pragma once

#include <gtk/gtk.h>
#include <string>

namespace spinel::shot {

/// Choose the best installed tesseract language pack spec from `tesseract --list-langs` output.
std::string select_tesseract_langs(const std::string &list_langs_output);

/// Clean raw OCR text: strip form feeds/CR and collapse spurious spaces between CJK glyphs
/// while preserving English word spacing, code indentation, and line breaks.
std::string clean_ocr_text(const std::string &raw);

/// Run pure local offline OCR using tesseract on `image_path`.
bool run_local_ocr(const std::string &image_path, std::string &text_out, std::string &error_out);

/// Copy UTF-8 text to clipboard via GDK clipboard and wl-copy fallback.
bool copy_ocr_text_to_clipboard(const std::string &text);

/// Present a native GTK4 dialog displaying recognized OCR text with copy/close buttons.
void show_ocr_result_dialog(GtkWindow *parent, const std::string &text, bool copied_already);

}  // namespace spinel::shot
