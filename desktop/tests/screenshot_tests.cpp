#include "screenshot/document.hpp"
#include "screenshot/ocr.hpp"
#include <glib.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <sys/stat.h>
#include <sys/resource.h>
#include <csignal>

using namespace spinel::shot;
namespace fs = std::filesystem;
int failures = 0;
#define CHECK(value) do { if (!(value)) { std::cerr << "FAIL line " << __LINE__ << ": " #value "\n"; ++failures; } } while (0)
std::uint32_t pixel(cairo_surface_t *surface, int x, int y) {
    cairo_surface_flush(surface);
    return reinterpret_cast<std::uint32_t *>(cairo_image_surface_get_data(surface) + y * cairo_image_surface_get_stride(surface))[x];
}
bool equal(cairo_surface_t *a, cairo_surface_t *b) {
    for (int y = 0; y < 96; ++y) for (int x = 0; x < 128; ++x) if (pixel(a,x,y) != pixel(b,x,y)) return false;
    return true;
}
int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "--write-error") {
        Document doc; std::string error;
        if (!doc.load(argv[2], error)) return 2;
        struct rlimit limit{};
        if (getrlimit(RLIMIT_FSIZE, &limit) != 0) return 2;
        limit.rlim_cur = 128;
        std::signal(SIGXFSZ, SIG_IGN);
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) return 2;
        return !doc.save(argv[3], error) && !error.empty() ? 0 : 1;
    }
    char *directory = g_dir_make_tmp("spinel-shot-model-XXXXXX", nullptr);
    if (!directory) return 2;
    const fs::path root(directory); g_free(directory);
    Surface input(cairo_image_surface_create(CAIRO_FORMAT_ARGB32,128,96));
    for (int y=0; y<96; ++y) for (int x=0; x<128; ++x)
        reinterpret_cast<std::uint32_t *>(cairo_image_surface_get_data(input.get()) + y*cairo_image_surface_get_stride(input.get()))[x] =
            0xff000000u | ((x*3u)%256 << 16) | ((y*5u)%256 << 8) | ((x+y)*7u)%256;
    cairo_surface_mark_dirty(input.get());
    const auto source = (root/"原图 with spaces.png").string();
    CHECK(cairo_surface_write_to_png(input.get(),source.c_str()) == CAIRO_STATUS_SUCCESS);
    Document doc; std::string error;
    CHECK(doc.load(source,error)); CHECK(doc.width()==128 && doc.height()==96);
    CHECK(!doc.can_undo() && !doc.can_redo());
    auto base=doc.render(); CHECK(equal(base.get(),input.get()));
    Mark rect; rect.tool=Tool::Rectangle; rect.from={90,70}; rect.to={20,15}; rect.width=4;
    CHECK(doc.add(rect)); auto rectangle=doc.render();
    CHECK((pixel(rectangle.get(),20,40) & 0xff0000) == 0xff0000);
    CHECK(pixel(rectangle.get(),5,5)==pixel(base.get(),5,5));
    CHECK(doc.undo()); auto undone=doc.render(); CHECK(equal(undone.get(),base.get()));
    CHECK(doc.redo()); auto redone=doc.render(); CHECK(equal(redone.get(),rectangle.get()));
    CHECK(doc.undo());
    Mark arrow; arrow.from={10,80}; arrow.to={110,20};
    CHECK(doc.add(arrow)); CHECK(!doc.can_redo()); auto arrows=doc.render(); CHECK(!equal(arrows.get(),base.get()));
    CHECK(doc.undo());
    Mark text; text.tool=Tool::Text; text.from={4,4}; text.text="中文 Spinel <>&"; text.font_size=20;
    CHECK(doc.add(text)); auto words=doc.render(); CHECK(!equal(words.get(),base.get()));
    CHECK(doc.undo()); CHECK(doc.add(rect));
    Mark mosaic; mosaic.tool=Tool::Mosaic; mosaic.from={75,65}; mosaic.to={11,13}; mosaic.block_size=16;
    CHECK(doc.add(mosaic)); auto covered=doc.render();
    // Redact the rendered composite, including earlier vector annotations.
    for (int y=13; y<29; ++y) for (int x=11; x<27; ++x) CHECK(pixel(covered.get(),x,y)==pixel(covered.get(),11,13));
    CHECK(pixel(covered.get(),10,40)==pixel(rectangle.get(),10,40));
    CHECK(doc.undo()); auto unredacted=doc.render(); CHECK(equal(unredacted.get(),rectangle.get()));
    CHECK(doc.redo());
    const auto output=(root/"标注后的截图.png").string();
    CHECK(doc.save(output,error));
    Document flattened; CHECK(flattened.load(output,error)); CHECK(!flattened.can_undo());
    auto exported=flattened.render(); CHECK(equal(exported.get(),covered.get()));
    struct stat info{}; CHECK(stat(output.c_str(),&info)==0 && (info.st_mode & 0777)==0600);
    const auto count=std::distance(fs::directory_iterator(root),fs::directory_iterator{});
    CHECK(!doc.save(root.string(),error)); CHECK(!error.empty());
    CHECK(count==std::distance(fs::directory_iterator(root),fs::directory_iterator{}));
    // A real short/failed write must leave an existing screenshot untouched,
    // clean the temporary file and retain its private permissions.
    gchar *child[] = {argv[0], const_cast<char *>("--write-error"), const_cast<char *>(source.c_str()), const_cast<char *>(output.c_str()), nullptr};
    int child_status = -1;
    CHECK(g_spawn_sync(nullptr, child, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, nullptr, &child_status, nullptr));
    CHECK(child_status == 0 && count==std::distance(fs::directory_iterator(root),fs::directory_iterator{}));
    Document retained; CHECK(retained.load(output,error));
    auto retained_image=retained.render(); CHECK(equal(retained_image.get(),covered.get()));
    CHECK(!doc.load((root/"missing.png").string(),error)); CHECK(doc.width()==128);
    Mark tiny; tiny.from={1,1}; tiny.to={1,1}; CHECK(!doc.add(tiny));
    Mark invalid_text; invalid_text.tool=Tool::Text; invalid_text.text=""; CHECK(!doc.add(invalid_text));
    Mark clipped=mosaic; clipped.from={-100,-100}; clipped.to={999,999}; CHECK(doc.add(clipped));
    auto clipped_image=doc.render(); CHECK(cairo_surface_status(clipped_image.get())==CAIRO_STATUS_SUCCESS);
    auto view=Viewport::fit(1000,600,3840,2160);
    auto corner=view.image({view.x,view.y}); CHECK(std::abs(corner.x)<1e-9 && std::abs(corner.y)<1e-9);
    auto end=view.image({view.x+3840*view.scale,view.y+2160*view.scale});
    CHECK(std::abs(end.x-3840)<1e-9 && std::abs(end.y-2160)<1e-9);
    Document crop; CHECK(crop.load(source.c_str(),error));
    CHECK(crop.crop({100.5,70.5},{10.25,20.25}));
    CHECK(crop.width()==91 && crop.height()==51);
    auto selected=crop.render();
    CHECK(pixel(selected.get(),0,0)==pixel(input.get(),10,20));
    CHECK(pixel(selected.get(),90,50)==pixel(input.get(),100,70));
    CHECK(!crop.can_undo() && !crop.can_redo());
    CHECK(!crop.crop({2,2},{2,20}));
    CHECK(!crop.crop({NAN,0},{10,10}));
    CHECK(crop.width()==91 && crop.height()==51);
    CHECK(crop.crop({-10,-20},{1000,1000}));
    CHECK(crop.width()==91 && crop.height()==51);

    // Offline OCR language selection & CJK text cleanup
    CHECK(select_tesseract_langs("List of available languages in \"/usr/share/tessdata/\" (3):\nchi_sim\neng\nosd\n") == "chi_sim+eng");
    CHECK(select_tesseract_langs("List of available languages:\nchi_sim\n") == "chi_sim");
    CHECK(select_tesseract_langs("List of available languages:\neng\nosd\n") == "eng");
    CHECK(select_tesseract_langs("") == "");
    CHECK(clean_ocr_text("你 好 世 界\r\nHello World  2026\f\n") == "你好世界\nHello World  2026");
    CHECK(clean_ocr_text("  缩 进 测 试 与 English words\n\n\n第 二 段\n") == "  缩进测试与 English words\n\n第二段");

    fs::remove_all(root);
    if (!failures) std::cout << "PASS arrows, reverse rectangles, Unicode text, composite pixelation, history, PNG export, scaled coordinates and offline OCR cleanup\n";
    return failures ? 1 : 0;
}
