#include "test_harness.hpp"
#include "icon_resolver.hpp"
#include "window_identity.hpp"

#include <cstring>
#include <fstream>
#include <vector>

namespace spinel_test {
namespace {

void push_u16le(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void push_u32le(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void push_i32le(std::vector<uint8_t> &out, int32_t v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    push_u32le(out, u);
}

bool write_bytes(const fs::path &p, const std::vector<uint8_t> &bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return ofs.good();
}

bool is_valid_png_file(const std::string &path) {
    if (path.empty()) return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    uint8_t hdr[8]{};
    if (!ifs.read(reinterpret_cast<char *>(hdr), 8)) return false;
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    return std::memcmp(hdr, kPngMagic, 8) == 0;
}

std::vector<uint8_t> make_dib_icon(int w, int h, int bpp) {
    std::vector<uint8_t> dib;
    push_u32le(dib, 40);
    push_i32le(dib, w);
    push_i32le(dib, h * 2);
    push_u16le(dib, 1);
    push_u16le(dib, static_cast<uint16_t>(bpp));
    push_u32le(dib, 0);  // BI_RGB
    size_t xor_stride = ((static_cast<size_t>(w) * bpp + 31u) / 32u) * 4u;
    size_t and_stride = ((static_cast<size_t>(w) + 31u) / 32u) * 4u;
    size_t img_sz = xor_stride * h + and_stride * h;
    push_u32le(dib, static_cast<uint32_t>(img_sz));
    push_i32le(dib, 0);
    push_i32le(dib, 0);
    push_u32le(dib, 0);
    push_u32le(dib, 0);

    size_t xor_off = dib.size();
    dib.resize(xor_off + img_sz, 0);
    for (int y = 0; y < h; ++y) {
        uint8_t *row = dib.data() + xor_off + static_cast<size_t>(y) * xor_stride;
        for (int x = 0; x < w; ++x) {
            if (bpp == 32) {
                row[x * 4 + 0] = 0xFF;
                row[x * 4 + 1] = 0x80;
                row[x * 4 + 2] = 0x20;
                row[x * 4 + 3] = 0xFF;
            } else if (bpp == 24) {
                row[x * 3 + 0] = 0x10;
                row[x * 3 + 1] = 0xC0;
                row[x * 3 + 2] = 0xF0;
            }
        }
    }
    return dib;
}

std::vector<uint8_t> make_synthetic_ico(const std::vector<std::tuple<int, int, int, std::vector<uint8_t>>> &entries) {
    std::vector<uint8_t> ico;
    push_u16le(ico, 0);
    push_u16le(ico, 1);
    push_u16le(ico, static_cast<uint16_t>(entries.size()));
    uint32_t offset = 6u + static_cast<uint32_t>(entries.size()) * 16u;
    for (const auto &[w, h, bpp, payload] : entries) {
        ico.push_back(static_cast<uint8_t>(w >= 256 ? 0 : w));
        ico.push_back(static_cast<uint8_t>(h >= 256 ? 0 : h));
        ico.push_back(0);
        ico.push_back(0);
        push_u16le(ico, 1);
        push_u16le(ico, static_cast<uint16_t>(bpp));
        push_u32le(ico, static_cast<uint32_t>(payload.size()));
        push_u32le(ico, offset);
        offset += static_cast<uint32_t>(payload.size());
    }
    for (const auto &[w, h, bpp, payload] : entries) {
        (void)w; (void)h; (void)bpp;
        ico.insert(ico.end(), payload.begin(), payload.end());
    }
    return ico;
}

std::vector<uint8_t> make_synthetic_pe32_with_icons() {
    // Minimal PE32 with 1 section (.rsrc) at RVA 0x1000, file offset 0x200.
    // Resource tree:
    //   Root (off 0): Type 3 (RT_ICON) -> off 0x30, Type 14 (RT_GROUP_ICON) -> off 0x70
    //   RT_ICON dir (0x30): ID 1 -> off 0x48, ID 2 -> off 0x58
    //   RT_ICON 1 data entry (0x48), RT_ICON 2 data entry (0x58)
    //   RT_GROUP_ICON dir (0x70): ID 1 -> off 0x90, ID 101 -> off 0xA0
    //   Group 1 data entry (0x90), Group 101 data entry (0xA0)
    //   Payloads starting at 0xC0 inside .rsrc
    std::vector<uint8_t> pe(0x200, 0);
    pe[0] = 'M'; pe[1] = 'Z';
    uint32_t pe_off = 0x80;
    std::memcpy(pe.data() + 0x3C, &pe_off, 4);
    pe[pe_off + 0] = 'P'; pe[pe_off + 1] = 'E';
    // COFF FileHeader at pe_off + 4
    pe[pe_off + 4 + 2] = 1;  // NumberOfSections = 1
    pe[pe_off + 4 + 16] = 0xE0; // SizeOfOptionalHeader = 224 (PE32)
    // OptionalHeader at pe_off + 24 (0x98)
    uint32_t opt_off = pe_off + 24;
    pe[opt_off + 0] = 0x0B; pe[opt_off + 1] = 0x01; // PE32 magic 0x010B
    uint32_t n_rva = 16;
    std::memcpy(pe.data() + opt_off + 92, &n_rva, 4);

    std::vector<uint8_t> rsrc(0xC0, 0);
    auto write_dir_hdr = [&](uint32_t off, uint16_t n_id) {
        rsrc[off + 14] = static_cast<uint8_t>(n_id & 0xFFu);
        rsrc[off + 15] = static_cast<uint8_t>((n_id >> 8) & 0xFFu);
    };
    auto write_dir_ent = [&](uint32_t off, uint32_t id, bool is_dir, uint32_t target_off) {
        uint32_t val = target_off | (is_dir ? 0x80000000u : 0u);
        std::memcpy(rsrc.data() + off, &id, 4);
        std::memcpy(rsrc.data() + off + 4, &val, 4);
    };
    auto write_data_ent = [&](uint32_t off, uint32_t payload_rsrc_off, uint32_t sz) {
        uint32_t rva = 0x1000u + payload_rsrc_off;
        std::memcpy(rsrc.data() + off, &rva, 4);
        std::memcpy(rsrc.data() + off + 4, &sz, 4);
    };

    write_dir_hdr(0x00, 2);
    write_dir_ent(0x10, 3, true, 0x30);
    write_dir_ent(0x18, 14, true, 0x70);

    write_dir_hdr(0x30, 2);
    write_dir_ent(0x40, 1, false, 0x50);
    write_dir_ent(0x48, 2, false, 0x60);

    write_dir_hdr(0x70, 2);
    write_dir_ent(0x80, 1, false, 0x90);
    write_dir_ent(0x88, 101, false, 0xA0);

    auto icon1 = make_dib_icon(16, 16, 32);
    auto icon2 = make_dib_icon(24, 24, 32);

    auto make_grp = [](int w, int h, int bpp, uint32_t sz, uint16_t nid) {
        std::vector<uint8_t> g;
        push_u16le(g, 0);
        push_u16le(g, 1);
        push_u16le(g, 1);
        g.push_back(static_cast<uint8_t>(w));
        g.push_back(static_cast<uint8_t>(h));
        g.push_back(0);
        g.push_back(0);
        push_u16le(g, 1);
        push_u16le(g, static_cast<uint16_t>(bpp));
        push_u32le(g, sz);
        push_u16le(g, nid);
        return g;
    };
    auto grp1 = make_grp(16, 16, 32, static_cast<uint32_t>(icon1.size()), 1);
    auto grp101 = make_grp(24, 24, 32, static_cast<uint32_t>(icon2.size()), 2);

    uint32_t off_icon1 = static_cast<uint32_t>(rsrc.size());
    rsrc.insert(rsrc.end(), icon1.begin(), icon1.end());
    uint32_t off_icon2 = static_cast<uint32_t>(rsrc.size());
    rsrc.insert(rsrc.end(), icon2.begin(), icon2.end());
    uint32_t off_grp1 = static_cast<uint32_t>(rsrc.size());
    rsrc.insert(rsrc.end(), grp1.begin(), grp1.end());
    uint32_t off_grp101 = static_cast<uint32_t>(rsrc.size());
    rsrc.insert(rsrc.end(), grp101.begin(), grp101.end());

    write_data_ent(0x50, off_icon1, static_cast<uint32_t>(icon1.size()));
    write_data_ent(0x60, off_icon2, static_cast<uint32_t>(icon2.size()));
    write_data_ent(0x90, off_grp1, static_cast<uint32_t>(grp1.size()));
    write_data_ent(0xA0, off_grp101, static_cast<uint32_t>(grp101.size()));

    // Resource DataDirectory[2] at opt_off + 96 + 16
    uint32_t rsrc_rva = 0x1000u;
    uint32_t rsrc_sz = static_cast<uint32_t>(rsrc.size());
    std::memcpy(pe.data() + opt_off + 96 + 16, &rsrc_rva, 4);
    std::memcpy(pe.data() + opt_off + 96 + 20, &rsrc_sz, 4);

    // Section header at opt_off + 224 (0x178)
    uint32_t sec_off = opt_off + 0xE0;
    std::memcpy(pe.data() + sec_off, ".rsrc\0\0\0", 8);
    std::memcpy(pe.data() + sec_off + 8, &rsrc_sz, 4);
    std::memcpy(pe.data() + sec_off + 12, &rsrc_rva, 4);
    std::memcpy(pe.data() + sec_off + 16, &rsrc_sz, 4);
    uint32_t raw_ptr = 0x200u;
    std::memcpy(pe.data() + sec_off + 20, &raw_ptr, 4);

    pe.insert(pe.end(), rsrc.begin(), rsrc.end());
    return pe;
}

std::vector<uint8_t> make_synthetic_lnk(const std::string &local_base_path,
                                        const std::string &work_dir,
                                        const std::string &icon_loc,
                                        int32_t icon_index) {
    std::vector<uint8_t> lnk(76, 0);
    uint32_t hdr_sz = 0x4Cu;
    std::memcpy(lnk.data(), &hdr_sz, 4);
    static constexpr uint8_t kClsid[16] = {
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
    };
    std::memcpy(lnk.data() + 4, kClsid, 16);
    // HasLinkInfo(0x02) | HasWorkingDir(0x10) | HasIconLocation(0x40) | IsUnicode(0x80)
    uint32_t flags = 0x02u | 0x10u | 0x40u | 0x80u;
    std::memcpy(lnk.data() + 0x14, &flags, 4);
    std::memcpy(lnk.data() + 0x38, &icon_index, 4);

    // LinkInfo block (ANSI LocalBasePath)
    uint32_t li_hdr_sz = 28;
    uint32_t li_sz = li_hdr_sz + static_cast<uint32_t>(local_base_path.size()) + 1u + 1u;
    push_u32le(lnk, li_sz);
    push_u32le(lnk, li_hdr_sz);
    push_u32le(lnk, 0x01u);  // VolumeIDAndLocalBasePath
    push_u32le(lnk, 0);      // VolumeIDOffset
    push_u32le(lnk, li_hdr_sz); // LocalBasePathOffset
    push_u32le(lnk, 0);      // CommonNetworkRelativeLinkOffset
    push_u32le(lnk, li_hdr_sz + static_cast<uint32_t>(local_base_path.size()) + 1u); // CommonPathSuffixOffset
    lnk.insert(lnk.end(), local_base_path.begin(), local_base_path.end());
    lnk.push_back('\0');
    lnk.push_back('\0'); // empty CommonPathSuffix

    auto append_utf16_str = [&](const std::string &s) {
        push_u16le(lnk, static_cast<uint16_t>(s.size()));
        for (unsigned char ch : s) push_u16le(lnk, ch);
    };
    append_utf16_str(work_dir);
    append_utf16_str(icon_loc);
    push_u32le(lnk, 0); // TerminalBlock
    return lnk;
}

void test_ico_and_pe_extraction(const fs::path &sandbox) {
    // 1. DIB-only .ico (24-bit BGR 8x8 + 32-bit BGRA 16x16)
    fs::path dib_ico = sandbox / "dib_only.ico";
    EXPECT(write_bytes(dib_ico, make_synthetic_ico({
        {8, 8, 24, make_dib_icon(8, 8, 24)},
        {16, 16, 32, make_dib_icon(16, 16, 32)}
    })));
    std::string dib_png = spinel::icons::extract_windows_icon(dib_ico, 0);
    EXPECT(is_valid_png_file(dib_png));
    EXPECT(spinel::icons::extract_windows_icon(dib_ico, 0) == dib_png);

    // 2. Mixed .ico with PNG entry
    std::vector<uint8_t> png_payload = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
                                        0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 1};
    fs::path mixed_ico = sandbox / "mixed.ico";
    EXPECT(write_bytes(mixed_ico, make_synthetic_ico({
        {16, 16, 32, make_dib_icon(16, 16, 32)},
        {64, 64, 32, png_payload}
    })));
    std::string mixed_png = spinel::icons::extract_windows_icon(mixed_ico, 0);
    EXPECT(is_valid_png_file(mixed_png));

    // 3. PE32 .exe with RT_GROUP_ICON + RT_ICON (index 0 and negative resource ID -101)
    fs::path pe_exe = sandbox / "sample.exe";
    EXPECT(write_bytes(pe_exe, make_synthetic_pe32_with_icons()));
    std::string pe_png0 = spinel::icons::extract_windows_icon(pe_exe, 0);
    std::string pe_png101 = spinel::icons::extract_windows_icon(pe_exe, -101);
    EXPECT(is_valid_png_file(pe_png0));
    EXPECT(is_valid_png_file(pe_png101));
    EXPECT(pe_png0 != pe_png101);
}

void test_windows_lnk_and_wine_catalog(const fs::path &sandbox) {
    // Create managed UMU-Proton prefix under XDG_DATA_HOME/spinelos/windows/apps/<64-hex>
    const std::string app_hash(64, 'a');
    const fs::path data_home = fs::path(g_get_user_data_dir());
    const fs::path prefix = data_home / "spinelos/windows/apps" / app_hash;
    const fs::path drive_c = prefix / "drive_c";
    const fs::path exe_dir = drive_c / "program files/demoapp";
    const fs::path exe_path = exe_dir / "demo.exe";
    const fs::path lnk_path = drive_c / "ProgramData/Microsoft/Windows/Start Menu/Programs/DemoApp/Demo App.lnk";

    EXPECT(write_bytes(exe_path, make_synthetic_pe32_with_icons()));
    EXPECT(write_bytes(lnk_path, make_synthetic_lnk(
        "C:\\Program Files\\DemoApp\\Demo.exe",
        "%ProgramFiles%\\DemoApp",
        "C:\\Program Files\\DemoApp\\Demo.exe",
        -101)));

    // parse_windows_icon_spec checks
    fs::path spec_path;
    int spec_idx = 0;
    EXPECT(spinel::icons::parse_windows_icon_spec("\"C:\\Program Files\\DemoApp\\Demo.exe\",-101",
                                                  drive_c, spec_path, spec_idx));
    EXPECT(spec_idx == -101 && spec_path.filename() == "demo.exe");
    EXPECT(!spinel::icons::parse_windows_icon_spec("C:\\..\\..\\etc\\passwd,0", drive_c, spec_path, spec_idx));

    spinel::icons::WindowsLinkInfo link_info;
    std::string lnk_png = spinel::icons::resolve_windows_lnk_icon(lnk_path, drive_c, &link_info);
    EXPECT(link_info.wm_class == "demo.exe");
    EXPECT(link_info.working_dir == fs::weakly_canonical(exe_dir));
    EXPECT(is_valid_png_file(lnk_png));

    // Verify list_wine_shortcuts & list_desktop_apps end-to-end
    const auto shortcuts = list_wine_shortcuts();
    bool found_shortcut = false;
    for (const auto &sc : shortcuts) {
        if (sc.name == "Demo App") {
            found_shortcut = true;
            EXPECT(is_valid_png_file(sc.icon));
            EXPECT(sc.wm_class == "demo.exe");
        }
    }
    EXPECT(found_shortcut);

    const auto apps = list_desktop_apps();
    bool found_app = false;
    for (const auto &a : apps) {
        if (a.name == "Demo App" && a.id.starts_with("wine:")) {
            found_app = true;
            EXPECT(is_valid_png_file(a.icon_path));
            EXPECT(a.icon_uri == "file://" + a.icon_path);
            EXPECT(a.startup_wm_class == "demo.exe");
        }
    }
    EXPECT(found_app);

    // Cleanup prefix so subsequent tests in core suite see clean Wine state
    std::error_code ec;
    fs::remove_all(data_home / "spinelos/windows", ec);
    (void)sandbox;
}

void test_steam_and_flat_icon_resolution(const fs::path &sandbox) {
    EXPECT(spinel::window_identity::extract_steam_appid("steam_app_1245620") == "1245620");
    EXPECT(spinel::window_identity::extract_steam_appid("STEAM_APP_730") == "730");
    EXPECT(spinel::window_identity::extract_steam_appid("steam_app_default").empty());
    EXPECT(spinel::window_identity::extract_steam_appid("steam_app_0").empty());
    EXPECT(spinel::window_identity::extract_steam_appid_from_text("steam steam://rungameid/570") == "570");
    EXPECT(spinel::window_identity::extract_steam_appid_from_text("steam_icon_730") == "730");

    const fs::path steam_root = fs::path(home_dir()) / ".local/share/Steam";
    const fs::path cache = steam_root / "appcache/librarycache";
    EXPECT(write_text_file((steam_root / "steamapps/libraryfolders.vdf").string(), "\"libraryfolders\" {}\n"));
    EXPECT(write_text_file((cache / "570/hashdir/library_600x900.jpg").string(), "jpg-cover"));
    EXPECT(write_text_file((cache / "730/0123456789abcdef0123456789abcdef01234567.png").string(), "png-sha"));
    EXPECT(write_text_file((cache / "730/hashdir/library_600x900.jpg").string(), "jpg-cover"));

    EXPECT(spinel::icons::resolve_steam_game_cover("570", {steam_root}).ends_with("library_600x900.jpg"));
    // Without square client icon, resolve_steam_game_icon falls back to nested cover
    EXPECT(spinel::icons::resolve_steam_game_icon("570", {steam_root}).ends_with("library_600x900.jpg"));
    // With SHA1 client icon in librarycache, prefer square client icon over cover
    EXPECT(spinel::icons::resolve_steam_game_icon("730", {steam_root}).ends_with(
        "0123456789abcdef0123456789abcdef01234567.png"));

    // High-res hicolor steam_icon_<appid> takes precedence over librarycache
    const fs::path hi_icon = fs::path(g_get_user_data_dir()) / "icons/hicolor/128x128/apps/steam_icon_730.png";
    EXPECT(write_text_file(hi_icon.string(), "hi-png"));
    EXPECT(spinel::icons::resolve_steam_game_icon("730", {steam_root}) == hi_icon.string());

    // Desktop file with Exec=steam steam://rungameid/570 resolves icon & startup_wm_class
    const fs::path apps_dir = fs::path(g_get_user_data_dir()) / "applications";
    const fs::path dota_desktop = apps_dir / "dota2.desktop";
    EXPECT(write_text_file(dota_desktop.string(),
        "[Desktop Entry]\nType=Application\nName=Dota 2\nExec=steam steam://rungameid/570\nIcon=steam_icon_570\n"));
    const auto apps = list_desktop_apps();
    bool saw_dota = false;
    for (const auto &a : apps) {
        if (a.id == "dota2") {
            saw_dota = true;
            EXPECT(a.startup_wm_class == "steam_app_570");
            EXPECT(a.icon_path.ends_with("library_600x900.jpg"));
        }
    }
    EXPECT(saw_dota);

    // Flat ~/.local/share/icons/ resolution + non-permanent negative cache
    spinel::icons::invalidate_icon_cache();
    EXPECT(spinel::icons::resolve_icon_path("spinel-late-flat-icon").empty());
    const fs::path flat_icon = fs::path(g_get_user_data_dir()) / "icons/spinel-late-flat-icon.png";
    EXPECT(write_text_file(flat_icon.string(), "late-png"));
    EXPECT(spinel::icons::resolve_icon_path("spinel-late-flat-icon") == flat_icon.string());

    // Case-insensitive filename fallback (e.g. org.spinelos.store -> org.spinelos.Store.svg)
    const fs::path camel_icon = fs::path(g_get_user_data_dir()) / "icons/hicolor/scalable/apps/org.spinelos.CamelTest.svg";
    EXPECT(write_text_file(camel_icon.string(), "<svg/>"));
    EXPECT(spinel::icons::resolve_icon_path("org.spinelos.cameltest") == camel_icon.string());

    // Window matching precision (no short substring theft)
    std::vector<DesktopAppInfo> catalog(4);
    catalog[0].id = "gitg"; catalog[0].name = "gitg"; catalog[0].icon_path = "/tmp/gitg.png";
    catalog[1].id = "github-desktop"; catalog[1].name = "GitHub Desktop"; catalog[1].icon_path = "/tmp/gh.png";
    catalog[2].id = "spinel-ubuntu-obsidian"; catalog[2].name = "Obsidian (on ubuntu)"; catalog[2].icon_path = "/tmp/obs.png";
    catalog[3].id = "wine:demo"; catalog[3].name = "Demo App"; catalog[3].startup_wm_class = "demo.exe";
    catalog[3].exec_name = "demo.exe"; catalog[3].icon_path = "/tmp/demo.png";

    EXPECT(find_desktop_app_for_window(catalog, "demo.exe", "Demo App - untitled") == &catalog[3]);
    EXPECT(find_desktop_app_for_window(catalog, "", "Demo App - Document.txt") == &catalog[3]);
    EXPECT(find_desktop_app_for_window(catalog, "obsidian", "vault - Obsidian") == &catalog[2]);
    EXPECT(find_desktop_app_for_window(catalog, "git", "git") == nullptr);
    EXPECT(find_desktop_app_for_window(catalog, "chromium", "GitHub Desktop - Release - Chromium") == nullptr);
    EXPECT(spinel::icons::resolve_icon_path("nonexistent-spinel-icon-99999").empty());

    std::error_code ec;
    fs::remove(dota_desktop, ec);
    fs::remove(hi_icon, ec);
    fs::remove(flat_icon, ec);
    fs::remove(camel_icon, ec);
    fs::remove_all(steam_root, ec);
    (void)sandbox;
}

}  // namespace

void run_icon_resolver_tests() {
    const fs::path sandbox = fs::path(home_dir()) / "icon-resolver-sandbox";
    std::error_code ec;
    fs::create_directories(sandbox, ec);
    test_ico_and_pe_extraction(sandbox);
    test_windows_lnk_and_wine_catalog(sandbox);
    test_steam_and_flat_icon_resolution(sandbox);
    fs::remove_all(sandbox, ec);
}

}  // namespace spinel_test
