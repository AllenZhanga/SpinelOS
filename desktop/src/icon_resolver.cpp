#include "icon_resolver.hpp"
#include "common.hpp"
#include "steam_runtime.hpp"
#include "window_identity.hpp"

#include <cairo.h>
#include <glib.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace spinel::icons {
namespace {

std::mutex g_icon_cache_mu;
std::unordered_map<std::string, std::string> g_icon_cache;

std::string lower_ascii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool ends_with_ci(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    return lower_ascii(s.substr(s.size() - suffix.size())) == lower_ascii(suffix);
}

bool is_windows_icon_container(const fs::path &p) {
    std::string ext = lower_ascii(p.extension().string());
    return ext == ".ico" || ext == ".exe" || ext == ".dll";
}

bool is_hex40(std::string_view s) {
    if (s.size() != 40) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

uint16_t read_u16le(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t read_i32le(const uint8_t *p) {
    uint32_t u = read_u32le(p);
    int32_t s = 0;
    std::memcpy(&s, &u, sizeof(s));
    return s;
}

bool read_file_bytes(const fs::path &path, std::vector<uint8_t> &out, size_t max_bytes) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    uintmax_t fsz = fs::file_size(path, ec);
    if (ec || fsz == 0 || fsz > max_bytes) return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.resize(static_cast<size_t>(fsz));
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(fsz)));
}

fs::path icon_cache_dir() {
    fs::path dir = fs::path(g_get_user_cache_dir()) / "spinelos/icons";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

bool write_file_atomic(const fs::path &target, const uint8_t *data, size_t len) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".tmp-" + std::to_string(::getpid()) + "-" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(len));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool has_png_magic(const uint8_t *data, size_t len) {
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    return len >= 8 && std::memcmp(data, kPngMagic, 8) == 0;
}

struct IconScoreCandidate {
    int score = -1;
    const uint8_t *bytes = nullptr;
    size_t len = 0;
};

int score_icon_dims(uint32_t w, uint32_t h, uint32_t bpp, bool is_png) {
    uint32_t ew = (w == 0) ? 256u : w;
    uint32_t eh = (h == 0) ? 256u : h;
    if (ew > 512 || eh > 512) return -1;
    int area_score = static_cast<int>(std::min<uint32_t>(ew * eh, 256u * 256u)) * 10;
    // Prefer up to 256x256, penalize tiny icons lightly relative to area
    int bpp_score = static_cast<int>(std::min<uint32_t>(bpp, 32u));
    return area_score + bpp_score + (is_png ? 50 : 0);
}

bool decode_dib_to_png_file(const uint8_t *dib, size_t len, const fs::path &out_png) {
    if (!dib || len < 40) return false;
    uint32_t hdr_size = read_u32le(dib + 0);
    if (hdr_size < 40 || hdr_size > len) return false;

    int32_t raw_w = read_i32le(dib + 4);
    int32_t raw_h = read_i32le(dib + 8);
    uint16_t planes = read_u16le(dib + 12);
    uint16_t bpp = read_u16le(dib + 14);
    uint32_t compression = read_u32le(dib + 16);
    uint32_t clr_used = read_u32le(dib + 32);

    if (planes != 1 || raw_w <= 0 || raw_w > 1024) return false;
    // ICO/RT_ICON DIBs encode combined XOR + AND mask height (2 * actual height).
    bool top_down = raw_h < 0;
    int64_t abs_h = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    if (abs_h < 2 || (abs_h % 2) != 0) return false;
    int width = static_cast<int>(raw_w);
    int height = static_cast<int>(abs_h / 2);
    if (height <= 0 || height > 1024) return false;

    if (bpp != 32 && bpp != 24 && bpp != 8 && bpp != 4 && bpp != 1) return false;
    if (compression != 0 && !(compression == 3 && bpp == 32)) return false;

    size_t offset = hdr_size;
    uint32_t r_mask = 0x00FF0000u, g_mask = 0x0000FF00u, b_mask = 0x000000FFu, a_mask = 0xFF000000u;
    if (compression == 3 && hdr_size == 40) {
        if (offset + 12 > len) return false;
        r_mask = read_u32le(dib + offset);
        g_mask = read_u32le(dib + offset + 4);
        b_mask = read_u32le(dib + offset + 8);
        offset += 12;
        if (offset + 4 <= len && (r_mask | g_mask | b_mask) != 0xFFFFFFFFu) {
            uint32_t maybe_a = read_u32le(dib + offset);
            if ((maybe_a & (r_mask | g_mask | b_mask)) == 0 && maybe_a == 0xFF000000u) {
                a_mask = maybe_a;
                offset += 4;
            }
        }
    }

    std::vector<uint32_t> palette;
    if (bpp <= 8) {
        uint32_t max_cols = 1u << bpp;
        uint32_t num_cols = (clr_used > 0 && clr_used <= max_cols) ? clr_used : max_cols;
        if (offset + static_cast<size_t>(num_cols) * 4 > len) return false;
        palette.resize(num_cols);
        for (uint32_t i = 0; i < num_cols; ++i) {
            const uint8_t *pe = dib + offset + i * 4;
            palette[i] = (static_cast<uint32_t>(pe[2]) << 16) | (static_cast<uint32_t>(pe[1]) << 8) |
                         static_cast<uint32_t>(pe[0]);
        }
        offset += static_cast<size_t>(num_cols) * 4;
    }

    size_t xor_stride = ((static_cast<size_t>(width) * bpp + 31u) / 32u) * 4u;
    size_t xor_bytes = xor_stride * static_cast<size_t>(height);
    if (offset + xor_bytes > len) return false;
    const uint8_t *xor_bits = dib + offset;
    offset += xor_bytes;

    size_t and_stride = ((static_cast<size_t>(width) + 31u) / 32u) * 4u;
    size_t and_bytes = and_stride * static_cast<size_t>(height);
    const uint8_t *and_bits = (offset + and_bytes <= len) ? (dib + offset) : nullptr;

    auto extract_masked = [](uint32_t px, uint32_t mask) -> uint8_t {
        if (mask == 0) return 0;
        int shift = 0;
        while (((mask >> shift) & 1u) == 0 && shift < 32) ++shift;
        uint32_t m = mask >> shift;
        if (m == 0) return 0;
        uint32_t v = (px & mask) >> shift;
        return static_cast<uint8_t>((v * 255u) / m);
    };

    std::vector<uint32_t> argb(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
    bool any_nonzero_alpha = false;
    for (int y = 0; y < height; ++y) {
        int src_y = top_down ? y : (height - 1 - y);
        const uint8_t *srow = xor_bits + static_cast<size_t>(src_y) * xor_stride;
        for (int x = 0; x < width; ++x) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (bpp == 32) {
                if (compression == 3) {
                    uint32_t px = read_u32le(srow + x * 4);
                    r = extract_masked(px, r_mask);
                    g = extract_masked(px, g_mask);
                    b = extract_masked(px, b_mask);
                    a = extract_masked(px, a_mask);
                } else {
                    b = srow[x * 4 + 0];
                    g = srow[x * 4 + 1];
                    r = srow[x * 4 + 2];
                    a = srow[x * 4 + 3];
                }
                if (a != 0) any_nonzero_alpha = true;
            } else if (bpp == 24) {
                b = srow[x * 3 + 0];
                g = srow[x * 3 + 1];
                r = srow[x * 3 + 2];
            } else if (bpp == 8) {
                uint8_t idx = srow[x];
                uint32_t c = idx < palette.size() ? palette[idx] : 0u;
                r = static_cast<uint8_t>((c >> 16) & 0xFFu);
                g = static_cast<uint8_t>((c >> 8) & 0xFFu);
                b = static_cast<uint8_t>(c & 0xFFu);
            } else if (bpp == 4) {
                uint8_t byte = srow[x / 2];
                uint8_t idx = (x % 2 == 0) ? ((byte >> 4) & 0x0Fu) : (byte & 0x0Fu);
                uint32_t c = idx < palette.size() ? palette[idx] : 0u;
                r = static_cast<uint8_t>((c >> 16) & 0xFFu);
                g = static_cast<uint8_t>((c >> 8) & 0xFFu);
                b = static_cast<uint8_t>(c & 0xFFu);
            } else {
                uint8_t byte = srow[x / 8];
                uint8_t idx = (byte >> (7 - (x % 8))) & 1u;
                uint32_t c = idx < palette.size() ? palette[idx] : 0u;
                r = static_cast<uint8_t>((c >> 16) & 0xFFu);
                g = static_cast<uint8_t>((c >> 8) & 0xFFu);
                b = static_cast<uint8_t>(c & 0xFFu);
            }
            argb[static_cast<size_t>(y) * width + x] =
                (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
                (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }

    if ((bpp != 32 || !any_nonzero_alpha) && and_bits) {
        for (int y = 0; y < height; ++y) {
            int src_y = top_down ? y : (height - 1 - y);
            const uint8_t *arow = and_bits + static_cast<size_t>(src_y) * and_stride;
            for (int x = 0; x < width; ++x) {
                bool transparent = ((arow[x / 8] >> (7 - (x % 8))) & 1u) != 0;
                uint32_t &px = argb[static_cast<size_t>(y) * width + x];
                px = (px & 0x00FFFFFFu) | (transparent ? 0x00000000u : 0xFF000000u);
            }
        }
    } else if (bpp == 32 && !any_nonzero_alpha) {
        for (uint32_t &px : argb) px |= 0xFF000000u;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return false;
    }
    uint8_t *dst = cairo_image_surface_get_data(surf);
    int dst_stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < height; ++y) {
        auto *drow = reinterpret_cast<uint32_t *>(dst + y * dst_stride);
        for (int x = 0; x < width; ++x) {
            uint32_t px = argb[static_cast<size_t>(y) * width + x];
            uint32_t a = (px >> 24) & 0xFFu;
            uint32_t r = (px >> 16) & 0xFFu;
            uint32_t g = (px >> 8) & 0xFFu;
            uint32_t b = px & 0xFFu;
            uint32_t pr = (r * a + 127u) / 255u;
            uint32_t pg = (g * a + 127u) / 255u;
            uint32_t pb = (b * a + 127u) / 255u;
            drow[x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
        }
    }
    cairo_surface_mark_dirty(surf);

    std::error_code ec;
    fs::create_directories(out_png.parent_path(), ec);
    fs::path tmp = out_png;
    tmp += ".tmp-" + std::to_string(::getpid()) + "-" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    cairo_status_t st = cairo_surface_write_to_png(surf, tmp.c_str());
    cairo_surface_destroy(surf);
    if (st != CAIRO_STATUS_SUCCESS) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, out_png, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool save_raw_icon_payload_to_png(const uint8_t *data, size_t len, const fs::path &out_png) {
    if (!data || len < 16) return false;
    if (has_png_magic(data, len)) {
        return write_file_atomic(out_png, data, len);
    }
    return decode_dib_to_png_file(data, len, out_png);
}

bool extract_from_ico_bytes(const std::vector<uint8_t> &buf, const fs::path &out_png) {
    if (buf.size() < 6) return false;
    uint16_t reserved = read_u16le(buf.data() + 0);
    uint16_t type = read_u16le(buf.data() + 2);
    uint16_t count = read_u16le(buf.data() + 4);
    if (reserved != 0 || type != 1 || count == 0 || count > 256) return false;
    if (6u + static_cast<size_t>(count) * 16u > buf.size()) return false;

    IconScoreCandidate best;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t *ent = buf.data() + 6 + static_cast<size_t>(i) * 16u;
        uint8_t w = ent[0];
        uint8_t h = ent[1];
        uint16_t bpp = read_u16le(ent + 6);
        uint32_t bytes_in_res = read_u32le(ent + 8);
        uint32_t img_off = read_u32le(ent + 12);
        if (bytes_in_res < 16 || static_cast<uint64_t>(img_off) + bytes_in_res > buf.size()) continue;
        const uint8_t *payload = buf.data() + img_off;
        bool is_png = has_png_magic(payload, bytes_in_res);
        uint32_t eff_bpp = bpp;
        if (!is_png && bytes_in_res >= 16 && read_u32le(payload) >= 40) {
            eff_bpp = std::max<uint32_t>(eff_bpp, read_u16le(payload + 14));
        }
        int sc = score_icon_dims(w, h, eff_bpp, is_png);
        if (sc > best.score) {
            best = {sc, payload, bytes_in_res};
        }
    }
    if (!best.bytes) return false;
    return save_raw_icon_payload_to_png(best.bytes, best.len, out_png);
}

struct PeSection {
    uint32_t virtual_size = 0;
    uint32_t virtual_addr = 0;
    uint32_t raw_size = 0;
    uint32_t raw_ptr = 0;
};

struct PeResourceEntry {
    uint32_t name_or_id = 0;
    bool is_dir = false;
    uint32_t offset = 0;
};

std::vector<PeResourceEntry> read_pe_res_dir(const std::vector<uint8_t> &buf,
                                             uint32_t rsrc_base,
                                             uint32_t dir_off) {
    std::vector<PeResourceEntry> out;
    uint64_t base = static_cast<uint64_t>(rsrc_base) + dir_off;
    if (base + 16 > buf.size()) return out;
    uint16_t n_named = read_u16le(buf.data() + base + 12);
    uint16_t n_id = read_u16le(buf.data() + base + 14);
    uint32_t total = static_cast<uint32_t>(n_named) + static_cast<uint32_t>(n_id);
    if (total == 0 || total > 8192) return out;
    if (base + 16 + static_cast<uint64_t>(total) * 8 > buf.size()) return out;
    out.reserve(total);
    for (uint32_t i = 0; i < total; ++i) {
        const uint8_t *e = buf.data() + base + 16 + static_cast<uint64_t>(i) * 8;
        uint32_t name_or_id = read_u32le(e + 0);
        uint32_t off_raw = read_u32le(e + 4);
        out.push_back({name_or_id, (off_raw & 0x80000000u) != 0, off_raw & 0x7FFFFFFFu});
    }
    return out;
}

bool extract_from_pe_bytes(const std::vector<uint8_t> &buf, int icon_index, const fs::path &out_png) {
    if (buf.size() < 0x40 || buf[0] != 'M' || buf[1] != 'Z') return false;
    uint32_t pe_off = read_u32le(buf.data() + 0x3C);
    if (static_cast<uint64_t>(pe_off) + 24 > buf.size()) return false;
    if (std::memcmp(buf.data() + pe_off, "PE\0\0", 4) != 0) return false;

    const uint8_t *coff = buf.data() + pe_off + 4;
    uint16_t n_sections = read_u16le(coff + 2);
    uint16_t opt_size = read_u16le(coff + 16);
    if (n_sections == 0 || n_sections > 96 || opt_size < 96) return false;
    uint64_t opt_off = static_cast<uint64_t>(pe_off) + 24;
    uint64_t sec_off = opt_off + opt_size;
    if (sec_off + static_cast<uint64_t>(n_sections) * 40 > buf.size()) return false;

    uint16_t magic = read_u16le(buf.data() + opt_off);
    uint32_t dd_off_in_opt = 0;
    uint32_t n_rva_off_in_opt = 0;
    if (magic == 0x10B) {  // PE32
        n_rva_off_in_opt = 92;
        dd_off_in_opt = 96;
    } else if (magic == 0x20B) {  // PE32+
        n_rva_off_in_opt = 108;
        dd_off_in_opt = 112;
    } else {
        return false;
    }
    if (opt_size < dd_off_in_opt + 24) return false;
    uint32_t n_rva = read_u32le(buf.data() + opt_off + n_rva_off_in_opt);
    if (n_rva <= 2) return false;
    uint32_t rsrc_rva = read_u32le(buf.data() + opt_off + dd_off_in_opt + 2 * 8);
    uint32_t rsrc_sz = read_u32le(buf.data() + opt_off + dd_off_in_opt + 2 * 8 + 4);
    if (rsrc_rva == 0 || rsrc_sz == 0) return false;

    std::vector<PeSection> sections;
    sections.reserve(n_sections);
    for (uint16_t i = 0; i < n_sections; ++i) {
        const uint8_t *s = buf.data() + sec_off + static_cast<uint64_t>(i) * 40;
        sections.push_back({
            read_u32le(s + 8),
            read_u32le(s + 12),
            read_u32le(s + 16),
            read_u32le(s + 20)
        });
    }

    auto rva_to_off = [&](uint32_t rva, uint32_t size_needed, uint32_t &out_off) -> bool {
        for (const auto &sec : sections) {
            uint32_t span = std::max(sec.virtual_size, sec.raw_size);
            if (rva >= sec.virtual_addr && static_cast<uint64_t>(rva) < static_cast<uint64_t>(sec.virtual_addr) + span) {
                uint32_t rel = rva - sec.virtual_addr;
                if (static_cast<uint64_t>(rel) + size_needed > sec.raw_size) return false;
                uint64_t foff = static_cast<uint64_t>(sec.raw_ptr) + rel;
                if (foff + size_needed > buf.size()) return false;
                out_off = static_cast<uint32_t>(foff);
                return true;
            }
        }
        return false;
    };

    uint32_t rsrc_base = 0;
    if (!rva_to_off(rsrc_rva, 16, rsrc_base)) return false;

    auto read_data_entry = [&](uint32_t entry_off, uint32_t &data_file_off, uint32_t &data_size) -> bool {
        uint64_t p = static_cast<uint64_t>(rsrc_base) + entry_off;
        if (p + 16 > buf.size()) return false;
        uint32_t data_rva = read_u32le(buf.data() + p + 0);
        data_size = read_u32le(buf.data() + p + 4);
        if (data_size == 0 || data_size > 16u * 1024u * 1024u) return false;
        return rva_to_off(data_rva, data_size, data_file_off);
    };

    auto first_leaf_under = [&](uint32_t lvl2_dir_off, uint32_t &data_file_off, uint32_t &data_size) -> bool {
        for (const auto &lang : read_pe_res_dir(buf, rsrc_base, lvl2_dir_off)) {
            if (!lang.is_dir) {
                return read_data_entry(lang.offset, data_file_off, data_size);
            }
        }
        return false;
    };

    constexpr uint32_t kRtIcon = 3;
    constexpr uint32_t kRtGroupIcon = 14;
    uint32_t rt_icon_dir = 0, rt_group_dir = 0;
    bool has_rt_icon = false, has_rt_group = false;
    for (const auto &type_ent : read_pe_res_dir(buf, rsrc_base, 0)) {
        if (!type_ent.is_dir || (type_ent.name_or_id & 0x80000000u) != 0) continue;
        if (type_ent.name_or_id == kRtIcon) {
            rt_icon_dir = type_ent.offset;
            has_rt_icon = true;
        } else if (type_ent.name_or_id == kRtGroupIcon) {
            rt_group_dir = type_ent.offset;
            has_rt_group = true;
        }
    }
    if (!has_rt_icon || !has_rt_group) return false;

    auto groups = read_pe_res_dir(buf, rsrc_base, rt_group_dir);
    if (groups.empty()) return false;

    const PeResourceEntry *chosen_group = nullptr;
    if (icon_index < 0) {
        uint32_t wanted_id = static_cast<uint32_t>(-static_cast<int64_t>(icon_index));
        for (const auto &g : groups) {
            if ((g.name_or_id & 0x80000000u) == 0 && g.name_or_id == wanted_id) {
                chosen_group = &g;
                break;
            }
        }
    } else if (static_cast<size_t>(icon_index) < groups.size()) {
        chosen_group = &groups[static_cast<size_t>(icon_index)];
    }
    if (!chosen_group) chosen_group = &groups.front();

    uint32_t grp_off = 0, grp_sz = 0;
    if (chosen_group->is_dir) {
        if (!first_leaf_under(chosen_group->offset, grp_off, grp_sz)) return false;
    } else {
        if (!read_data_entry(chosen_group->offset, grp_off, grp_sz)) return false;
    }
    if (grp_sz < 6 || static_cast<uint64_t>(grp_off) + grp_sz > buf.size()) return false;

    const uint8_t *grp = buf.data() + grp_off;
    uint16_t grp_type = read_u16le(grp + 2);
    uint16_t grp_count = read_u16le(grp + 4);
    if (grp_type != 1 || grp_count == 0 || grp_count > 256) return false;
    if (6u + static_cast<size_t>(grp_count) * 14u > grp_sz) return false;

    auto icon_entries = read_pe_res_dir(buf, rsrc_base, rt_icon_dir);
    IconScoreCandidate best;
    for (uint16_t i = 0; i < grp_count; ++i) {
        const uint8_t *ge = grp + 6 + static_cast<size_t>(i) * 14u;
        uint8_t w = ge[0];
        uint8_t h = ge[1];
        uint16_t bpp = read_u16le(ge + 6);
        uint16_t nid = read_u16le(ge + 12);

        uint32_t icon_off = 0, icon_sz = 0;
        bool found = false;
        for (const auto &ie : icon_entries) {
            if ((ie.name_or_id & 0x80000000u) == 0 && ie.name_or_id == nid) {
                if (ie.is_dir) found = first_leaf_under(ie.offset, icon_off, icon_sz);
                else found = read_data_entry(ie.offset, icon_off, icon_sz);
                break;
            }
        }
        if (!found || icon_sz < 16 || static_cast<uint64_t>(icon_off) + icon_sz > buf.size()) continue;
        const uint8_t *payload = buf.data() + icon_off;
        bool is_png = has_png_magic(payload, icon_sz);
        uint32_t eff_bpp = bpp;
        if (!is_png && icon_sz >= 16 && read_u32le(payload) >= 40) {
            eff_bpp = std::max<uint32_t>(eff_bpp, read_u16le(payload + 14));
        }
        int sc = score_icon_dims(w, h, eff_bpp, is_png);
        if (sc > best.score) {
            best = {sc, payload, icon_sz};
        }
    }
    if (!best.bytes) return false;
    return save_raw_icon_payload_to_png(best.bytes, best.len, out_png);
}

std::string decode_utf16le_fixed(const uint8_t *data, size_t max_bytes) {
    std::vector<gunichar2> units;
    units.reserve(max_bytes / 2);
    for (size_t i = 0; i + 1 < max_bytes; i += 2) {
        uint16_t u = read_u16le(data + i);
        if (u == 0) break;
        units.push_back(u);
    }
    if (units.empty()) return {};
    g_autofree gchar *utf8 = g_utf16_to_utf8(units.data(), static_cast<glong>(units.size()), nullptr, nullptr, nullptr);
    return utf8 ? std::string(utf8) : std::string{};
}

std::string decode_ansi_fixed(const uint8_t *data, size_t max_bytes) {
    size_t len = 0;
    while (len < max_bytes && data[len] != '\0') ++len;
    if (len == 0) return {};
    std::string raw(reinterpret_cast<const char *>(data), len);
    if (g_utf8_validate(raw.data(), static_cast<gssize>(raw.size()), nullptr)) return raw;
    g_autofree gchar *utf8 = g_convert(raw.data(), static_cast<gssize>(raw.size()), "UTF-8", "CP1252", nullptr, nullptr, nullptr);
    return utf8 ? std::string(utf8) : raw;
}

bool path_within_dir(const fs::path &path, const fs::path &dir) {
    std::error_code ec;
    fs::path cp = fs::weakly_canonical(path, ec);
    fs::path cd = fs::weakly_canonical(dir, ec);
    if (cp.empty() || cd.empty()) return false;
    const fs::path rel = cp.lexically_relative(cd);
    return !rel.empty() && !rel.is_absolute() && *rel.begin() != "..";
}

std::string infer_wine_user_name(const fs::path &lnk_path, const fs::path &drive_c) {
    std::error_code ec;
    fs::path rel = fs::weakly_canonical(lnk_path, ec).lexically_relative(fs::weakly_canonical(drive_c, ec));
    auto it = rel.begin();
    if (it != rel.end() && lower_ascii(it->string()) == "users") {
        ++it;
        if (it != rel.end() && !it->string().empty() && lower_ascii(it->string()) != "public") {
            return it->string();
        }
    }
    fs::path users_dir = drive_c / "users";
    if (fs::is_directory(users_dir, ec)) {
        for (const auto &ent : fs::directory_iterator(users_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (!ent.is_directory(ec)) continue;
            std::string nm = ent.path().filename().string();
            std::string low = lower_ascii(nm);
            if (low != "public" && low != "default" && low != "all users") return nm;
        }
    }
    return "steamuser";
}

std::string expand_windows_env(std::string s, const fs::path &lnk_path, const fs::path &drive_c) {
    const std::string user = infer_wine_user_name(lnk_path, drive_c);
    const std::pair<const char *, std::string> vars[] = {
        {"%programfiles(x86)%", "C:\\Program Files (x86)"},
        {"%programfiles%", "C:\\Program Files"},
        {"%programw6432%", "C:\\Program Files"},
        {"%commonprogramfiles(x86)%", "C:\\Program Files (x86)\\Common Files"},
        {"%commonprogramfiles%", "C:\\Program Files\\Common Files"},
        {"%systemroot%", "C:\\windows"},
        {"%windir%", "C:\\windows"},
        {"%systemdrive%", "C:"},
        {"%localappdata%", "C:\\users\\" + user + "\\AppData\\Local"},
        {"%appdata%", "C:\\users\\" + user + "\\AppData\\Roaming"},
        {"%userprofile%", "C:\\users\\" + user},
        {"%public%", "C:\\users\\Public"},
    };
    for (int pass = 0; pass < 2; ++pass) {
        std::string low = lower_ascii(s);
        bool replaced = false;
        for (const auto &[pat, val] : vars) {
            size_t pos = low.find(pat);
            if (pos != std::string::npos) {
                s.replace(pos, std::strlen(pat), val);
                replaced = true;
                break;
            }
        }
        if (!replaced) break;
    }
    return s;
}

fs::path resolve_windows_path_ci(const std::string &raw_win_path,
                                 const fs::path &drive_c,
                                 const fs::path &base_dir) {
    std::string p = trim_copy(raw_win_path);
    if (p.size() >= 2 && ((p.front() == '"' && p.back() == '"') || (p.front() == '\'' && p.back() == '\''))) {
        p = trim_copy(p.substr(1, p.size() - 2));
    }
    if (p.empty()) return {};
    std::replace(p.begin(), p.end(), '\\', '/');

    fs::path cur;
    std::string rest;
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
        if (std::tolower(static_cast<unsigned char>(p[0])) != 'c') return {};
        cur = drive_c;
        rest = p.substr(2);
    } else if (p.front() == '/') {
        // Might already be a POSIX path inside drive_c
        std::error_code ec;
        if (fs::exists(p, ec) && path_within_dir(p, drive_c)) return fs::weakly_canonical(p, ec);
        return {};
    } else {
        cur = base_dir.empty() ? drive_c : base_dir;
        rest = p;
    }

    std::error_code ec;
    fs::path canon_drive = fs::weakly_canonical(drive_c, ec);
    if (canon_drive.empty()) return {};

    std::stringstream ss(rest);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (!path_within_dir(cur.parent_path(), canon_drive) &&
                fs::weakly_canonical(cur.parent_path(), ec) != canon_drive) {
                return {};
            }
            cur = cur.parent_path();
            continue;
        }
        fs::path exact = cur / seg;
        if (fs::exists(exact, ec)) {
            cur = exact;
            continue;
        }
        if (!fs::is_directory(cur, ec)) return {};
        std::string target_low = lower_ascii(seg);
        bool matched = false;
        for (const auto &ent : fs::directory_iterator(cur, fs::directory_options::skip_permission_denied, ec)) {
            if (lower_ascii(ent.path().filename().string()) == target_low) {
                cur = ent.path();
                matched = true;
                break;
            }
        }
        if (!matched) return {};
    }

    if (!fs::exists(cur, ec) || !path_within_dir(cur, canon_drive)) return {};
    return fs::weakly_canonical(cur, ec);
}

std::string resolve_steam_game_icon_impl(const std::string &appid,
                                         const std::vector<fs::path> &roots_in) {
    if (!spinel::window_identity::is_positive_digits(appid)) return "";
    const std::string icon_name = "steam_icon_" + appid;
    const std::string home = home_dir();
    std::error_code ec;

    std::vector<fs::path> hicolor_roots;
    auto push_root = [&](const fs::path &r) {
        if (!r.empty() && std::find(hicolor_roots.begin(), hicolor_roots.end(), r) == hicolor_roots.end()) {
            hicolor_roots.push_back(r);
        }
    };
    push_root(fs::path(g_get_user_data_dir()) / "icons/hicolor");
    push_root(fs::path(home) / ".local/share/icons/hicolor");
    push_root("/usr/local/share/icons/hicolor");
    push_root("/usr/share/icons/hicolor");

    auto probe_hicolor_sizes = [&](const std::vector<const char *> &sizes) -> std::string {
        for (const auto &root : hicolor_roots) {
            if (!fs::is_directory(root, ec)) continue;
            for (const char *sz : sizes) {
                for (const char *ext : {".png", ".svg", ".xpm", ".ico"}) {
                    fs::path p = root / sz / "apps" / (icon_name + ext);
                    if (fs::is_regular_file(p, ec)) {
                        if (std::strcmp(ext, ".ico") == 0) {
                            std::string png = extract_windows_icon(p, 0);
                            if (!png.empty()) return png;
                        }
                        return p.string();
                    }
                }
            }
        }
        return "";
    };

    // 1. Prefer high-resolution hicolor square icons (>= 48px)
    if (std::string hi = probe_hicolor_sizes({"256x256", "128x128", "96x96", "64x64", "48x48", "scalable"});
        !hi.empty()) {
        return hi;
    }

    // 2. Inspect Steam's local librarycache for square client icons (including hashed SHA1 icon files)
    const auto roots = roots_in.empty() ? spinel::steam::discover_steam_roots(home) : roots_in;
    for (const auto &root : roots) {
        fs::path cache = root / "appcache/librarycache";
        for (const char *ext : {".png", ".jpg", ".webp"}) {
            for (const fs::path &cand : {cache / (appid + "_icon" + ext), cache / appid / (std::string("icon") + ext)}) {
                if (fs::is_regular_file(cand, ec)) return fs::absolute(cand, ec).string();
            }
        }
        fs::path app_dir = cache / appid;
        if (!fs::is_directory(app_dir, ec)) continue;
        auto scan_dir_for_square_icon = [&](const fs::path &dir) -> std::string {
            std::string icon_named;
            std::string sha_named;
            for (const auto &ent : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                std::string ext = lower_ascii(ent.path().extension().string());
                if (ext != ".png" && ext != ".jpg" && ext != ".webp") continue;
                std::string stem = ent.path().stem().string();
                std::string stem_low = lower_ascii(stem);
                if (stem_low == "icon" && icon_named.empty()) {
                    icon_named = fs::absolute(ent.path(), ec).string();
                } else if (is_hex40(stem) && sha_named.empty()) {
                    sha_named = fs::absolute(ent.path(), ec).string();
                }
            }
            if (!icon_named.empty()) return icon_named;
            return sha_named;
        };
        if (std::string hit = scan_dir_for_square_icon(app_dir); !hit.empty()) return hit;
        for (const auto &sub : fs::directory_iterator(app_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (!sub.is_directory(ec)) continue;
            if (std::string hit = scan_dir_for_square_icon(sub.path()); !hit.empty()) return hit;
        }
    }

    // 3. Lower-resolution hicolor icons (32x32, 24x24, 16x16)
    if (std::string lo = probe_hicolor_sizes({"32x32", "24x24", "16x16"}); !lo.empty()) {
        return lo;
    }

    // 4. Fallback to Steam library cover image (cropped/rounded in shell & CSS)
    return resolve_steam_game_cover(appid, roots);
}

std::string extract_asar_png_icon(const fs::path &asar_path, const std::string &slug) {
    std::ifstream ifs(asar_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return "";
    std::streamsize total_sz = ifs.tellg();
    if (total_sz < 32) return "";
    ifs.seekg(0, std::ios::beg);

    uint8_t hdr[16]{};
    if (!ifs.read(reinterpret_cast<char *>(hdr), 16)) return "";
    uint32_t pickle_sz = read_u32le(hdr + 4);
    uint32_t jlen = read_u32le(hdr + 12);
    if (jlen == 0 || jlen > 4u * 1024u * 1024u || 8ULL + pickle_sz > static_cast<uint64_t>(total_sz)) {
        return "";
    }

    std::string jstr(jlen, '\0');
    if (!ifs.read(&jstr[0], jlen)) return "";
    uint64_t base_offset = 8ULL + pickle_sz;

    for (const char *key : {"\"icon.png\":{", "\"code.png\":{", "\"logo.png\":{", "\"app.png\":{",
                            "\"512x512.png\":{", "\"256x256.png\":{", "\"128x128.png\":{"}) {
        size_t pos = jstr.find(key);
        if (pos == std::string::npos) continue;
        size_t obj_start = jstr.find('{', pos);
        size_t obj_end = jstr.find('}', obj_start);
        if (obj_start == std::string::npos || obj_end == std::string::npos) continue;
        std::string sub = jstr.substr(obj_start, obj_end - obj_start + 1);

        auto find_uint = [&](const char *field, uint64_t &out_val) -> bool {
            size_t fp = sub.find(field);
            if (fp == std::string::npos) return false;
            fp = sub.find(':', fp);
            if (fp == std::string::npos) return false;
            ++fp;
            while (fp < sub.size() && (sub[fp] == ' ' || sub[fp] == '"')) ++fp;
            if (fp >= sub.size() || !std::isdigit(static_cast<unsigned char>(sub[fp]))) return false;
            out_val = std::strtoull(sub.c_str() + fp, nullptr, 10);
            return true;
        };

        uint64_t sz = 0, off = 0;
        if (!find_uint("\"size\"", sz) || !find_uint("\"offset\"", off)) continue;
        if (sz < 16 || sz > 4ULL * 1024 * 1024 || base_offset + off + sz > static_cast<uint64_t>(total_sz)) continue;

        std::vector<uint8_t> bytes(static_cast<size_t>(sz));
        ifs.seekg(static_cast<std::streamoff>(base_offset + off), std::ios::beg);
        if (!ifs.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(sz))) continue;
        if (!has_png_magic(bytes.data(), bytes.size())) continue;

        fs::path out_png;
        if (!slug.empty()) {
            fs::path icon_dir = fs::path(g_get_user_data_dir()) / "icons/hicolor/256x256/apps";
            std::error_code ec;
            fs::create_directories(icon_dir, ec);
            out_png = icon_dir / ("spinelos-user-" + slug + ".png");
        } else {
            g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, asar_path.c_str(), -1);
            out_png = icon_cache_dir() / ("asar-" + std::string(hash) + ".png");
        }
        if (write_file_atomic(out_png, bytes.data(), bytes.size())) {
            return out_png.string();
        }
    }
    return "";
}

}  // namespace

void invalidate_icon_cache() {
    std::lock_guard<std::mutex> lock(g_icon_cache_mu);
    g_icon_cache.clear();
}

std::string resolve_icon_path(const std::string &icon_raw, const std::string &extra_theme_dir) {
    std::string icon = trim_copy(icon_raw);
    if (icon.empty()) return "";
    if (icon.size() >= 2 && ((icon.front() == '"' && icon.back() == '"') ||
                              (icon.front() == '\'' && icon.back() == '\''))) {
        icon = trim_copy(icon.substr(1, icon.size() - 2));
    }
    if (icon.empty()) return "";

    const std::string home = home_dir();
    const std::string user_data = g_get_user_data_dir() ? std::string(g_get_user_data_dir()) : "";
    const std::string user_cache = g_get_user_cache_dir() ? std::string(g_get_user_cache_dir()) : "";
    const std::string cache_key = home + "\n" + user_data + "\n" + user_cache + "\n" + extra_theme_dir + "\n" + icon;

    std::error_code ec;
    {
        std::lock_guard<std::mutex> lock(g_icon_cache_mu);
        auto it = g_icon_cache.find(cache_key);
        if (it != g_icon_cache.end()) {
            if (!it->second.empty() && fs::is_regular_file(it->second, ec)) {
                return it->second;
            }
            g_icon_cache.erase(it);
        }
    }

    auto cache_return = [&](std::string result) -> std::string {
        if (result.empty()) return "";  // Never permanently cache misses
        std::lock_guard<std::mutex> lock(g_icon_cache_mu);
        if (g_icon_cache.size() > 1024) g_icon_cache.clear();
        g_icon_cache[cache_key] = result;
        return result;
    };

    if (icon.front() == '/') {
        fs::path abs(icon);
        if (fs::is_regular_file(abs, ec)) {
            if (is_windows_icon_container(abs)) {
                std::string png = extract_windows_icon(abs, 0);
                if (!png.empty()) return cache_return(png);
            }
            return cache_return(abs.string());
        }
        return "";
    }

    const std::string icon_low = lower_ascii(icon);
    if (icon_low.starts_with("steam_icon_") || icon_low.starts_with("steam_app_")) {
        std::string appid = spinel::window_identity::extract_steam_appid_from_text(icon);
        if (!appid.empty()) {
            std::string steam_ico = resolve_steam_game_icon_impl(appid, {});
            if (!steam_ico.empty()) return cache_return(steam_ico);
        }
    }

    std::vector<fs::path> flat_roots;
    std::vector<fs::path> theme_roots;
    auto push_unique = [](std::vector<fs::path> &vec, const fs::path &p) {
        if (p.empty()) return;
        if (std::find(vec.begin(), vec.end(), p) == vec.end()) vec.push_back(p);
    };

    if (!extra_theme_dir.empty()) {
        fs::path ep(extra_theme_dir);
        push_unique(flat_roots, ep);
        push_unique(theme_roots, ep);
        push_unique(theme_roots, ep / "hicolor");
    }

    if (!user_data.empty()) {
        push_unique(flat_roots, fs::path(user_data) / "icons");
        push_unique(theme_roots, fs::path(user_data) / "icons/hicolor");
        push_unique(flat_roots, fs::path(user_data) / "pixmaps");
    }
    push_unique(flat_roots, fs::path(home) / ".local/share/icons");
    push_unique(theme_roots, fs::path(home) / ".local/share/icons/hicolor");
    push_unique(theme_roots, fs::path(home) / ".local/share/flatpak/exports/share/icons/hicolor");
    push_unique(theme_roots, "/var/lib/flatpak/exports/share/icons/hicolor");
    push_unique(theme_roots, "/usr/local/share/icons/hicolor");
    push_unique(theme_roots, "/usr/share/icons/hicolor");
    push_unique(theme_roots, "/usr/share/icons/Adwaita");

    if (const char *xdg_dirs = std::getenv("XDG_DATA_DIRS")) {
        std::stringstream ss(xdg_dirs);
        std::string dir;
        while (std::getline(ss, dir, ':')) {
            if (dir.empty()) continue;
            push_unique(theme_roots, fs::path(dir) / "icons/hicolor");
            push_unique(flat_roots, fs::path(dir) / "icons");
            push_unique(flat_roots, fs::path(dir) / "pixmaps");
        }
    }
    push_unique(flat_roots, fs::path(home) / ".local/share/pixmaps");
    push_unique(flat_roots, "/usr/local/share/pixmaps");
    push_unique(flat_roots, "/usr/share/pixmaps");

    static const std::array<const char *, 5> kExts = {"", ".svg", ".png", ".xpm", ".ico"};
    auto maybe_convert = [&](const fs::path &p) -> std::string {
        if (is_windows_icon_container(p)) {
            std::string png = extract_windows_icon(p, 0);
            if (!png.empty()) return png;
        }
        return p.string();
    };

    for (const auto &fdir : flat_roots) {
        if (!fs::is_directory(fdir, ec)) continue;
        for (const char *ext : kExts) {
            fs::path p = fdir / (icon + ext);
            if (fs::is_regular_file(p, ec)) {
                return cache_return(maybe_convert(p));
            }
        }
    }

    static const std::array<const char *, 23> kSubdirs = {
        "scalable/apps", "512x512/apps", "256x256/apps", "192x192/apps",
        "128x128/apps", "96x96/apps", "64x64/apps", "48x48/apps",
        "32x32/apps", "24x24/apps", "22x22/apps", "16x16/apps", "0x0/apps",
        "scalable/places", "scalable/categories", "scalable/mimetypes",
        "scalable/devices", "scalable/status",
        "48x48/categories", "48x48/devices", "48x48/status", "32x32/status", "24x24/status"
    };
    for (const auto &root : theme_roots) {
        if (!fs::is_directory(root, ec)) continue;
        for (const char *sub : kSubdirs) {
            fs::path dir = root / sub;
            if (!fs::is_directory(dir, ec)) continue;
            for (const char *ext : kExts) {
                fs::path p = dir / (icon + ext);
                if (fs::is_regular_file(p, ec)) {
                    return cache_return(maybe_convert(p));
                }
            }
        }
    }

    GMainContext *main_ctx = g_main_context_default();
    if (main_ctx && g_main_context_is_owner(main_ctx)) {
        if (GdkDisplay *disp = gdk_display_get_default()) {
            if (GtkIconTheme *theme = gtk_icon_theme_get_for_display(disp)) {
                if (!extra_theme_dir.empty()) {
                    gtk_icon_theme_add_search_path(theme, extra_theme_dir.c_str());
                }
                std::string lookup_name = icon;
                for (const char *sfx : {".png", ".svg", ".xpm", ".ico"}) {
                    if (ends_with_ci(lookup_name, sfx)) {
                        lookup_name.resize(lookup_name.size() - std::strlen(sfx));
                        break;
                    }
                }
                // Only extract the resolved file path; preloading starts GTK SVG worker threads early.
                if (gtk_icon_theme_has_icon(theme, lookup_name.c_str())) {
                    GtkIconPaintable *paintable = gtk_icon_theme_lookup_icon(
                        theme, lookup_name.c_str(), nullptr, 128, 1, GTK_TEXT_DIR_NONE, static_cast<GtkIconLookupFlags>(0));
                    if (paintable) {
                        std::string resolved;
                        if (GFile *gf = gtk_icon_paintable_get_file(paintable)) {
                            g_autofree char *fpath = g_file_get_path(gf);
                            if (fpath && fs::is_regular_file(fpath, ec)) {
                                std::string stem = lower_ascii(fs::path(fpath).stem().string());
                                if (stem != "image-missing" || lower_ascii(lookup_name) == "image-missing") {
                                    resolved = maybe_convert(fs::path(fpath));
                                }
                            }
                            g_object_unref(gf);
                        }
                        g_object_unref(paintable);
                        if (!resolved.empty()) return cache_return(resolved);
                    }
                }
            }
        }
    }

    if (icon.find('/') == std::string::npos) {
        std::string target_stem = icon_low;
        for (const char *sfx : {".svg", ".png", ".xpm", ".ico"}) {
            if (ends_with_ci(target_stem, sfx)) {
                target_stem.resize(target_stem.size() - std::strlen(sfx));
                break;
            }
        }
        auto ext_rank = [](const std::string &ext_low) -> int {
            if (ext_low == ".svg") return 4;
            if (ext_low == ".png") return 3;
            if (ext_low == ".xpm") return 2;
            if (ext_low == ".ico") return 1;
            return 0;
        };
        auto probe_dir_ci = [&](const fs::path &dir) -> std::string {
            if (!fs::is_directory(dir, ec)) return "";
            fs::path best;
            int best_rank = 0;
            for (const auto &ent : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                std::string ext_low = lower_ascii(ent.path().extension().string());
                int rank = ext_rank(ext_low);
                if (rank == 0) continue;
                std::string fname_low = lower_ascii(ent.path().filename().string());
                std::string stem_low = lower_ascii(ent.path().stem().string());
                if (stem_low == target_stem || fname_low == icon_low) {
                    if (rank > best_rank) {
                        best_rank = rank;
                        best = ent.path();
                    }
                }
            }
            return best.empty() ? "" : maybe_convert(best);
        };
        for (const auto &fdir : flat_roots) {
            if (std::string hit = probe_dir_ci(fdir); !hit.empty()) return cache_return(hit);
        }
        static const std::array<const char *, 13> kAppSubdirs = {
            "scalable/apps", "512x512/apps", "256x256/apps", "192x192/apps",
            "128x128/apps", "96x96/apps", "64x64/apps", "48x48/apps",
            "32x32/apps", "24x24/apps", "22x22/apps", "16x16/apps", "0x0/apps"
        };
        for (const auto &root : theme_roots) {
            if (!fs::is_directory(root, ec)) continue;
            for (const char *sub : kAppSubdirs) {
                if (std::string hit = probe_dir_ci(root / sub); !hit.empty()) return cache_return(hit);
            }
        }
    }
    return "";
}

std::string resolve_steam_game_cover(const std::string &appid,
                                     const std::vector<fs::path> &steam_roots) {
    if (!spinel::window_identity::is_positive_digits(appid)) return "";
    const auto roots = steam_roots.empty() ? spinel::steam::discover_steam_roots(home_dir()) : steam_roots;
    std::error_code ec;
    for (const auto &root : roots) {
        fs::path cache = root / "appcache/librarycache";
        std::vector<fs::path> candidates = {
            cache / (appid + "_library_600x900.jpg"),
            cache / appid / "library_600x900.jpg",
            cache / (appid + "_library_capsule.jpg"),
            cache / appid / "library_capsule.jpg",
            cache / (appid + "_header.jpg"),
            cache / appid / "header.jpg"
        };
        for (const auto &c : candidates) {
            if (fs::is_regular_file(c, ec)) return fs::absolute(c, ec).string();
        }

        fs::path app_dir = cache / appid;
        if (!fs::is_directory(app_dir, ec)) continue;
        std::string best_600, best_cap, best_hdr, best_other;
        auto inspect_dir = [&](const fs::path &dir) {
            for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                std::string ext = lower_ascii(entry.path().extension().string());
                if (ext != ".jpg" && ext != ".png" && ext != ".webp") continue;
                std::string fname = lower_ascii(entry.path().filename().string());
                if (fname.find("library_600x900") != std::string::npos && best_600.empty()) {
                    best_600 = fs::absolute(entry.path(), ec).string();
                } else if (fname.find("library_capsule") != std::string::npos && best_cap.empty()) {
                    best_cap = fs::absolute(entry.path(), ec).string();
                } else if (fname.find("header") != std::string::npos && best_hdr.empty()) {
                    best_hdr = fs::absolute(entry.path(), ec).string();
                } else if (fname.find("library") != std::string::npos && best_other.empty()) {
                    best_other = fs::absolute(entry.path(), ec).string();
                }
            }
        };
        inspect_dir(app_dir);
        for (const auto &sub : fs::directory_iterator(app_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (sub.is_directory(ec)) inspect_dir(sub.path());
        }
        if (!best_600.empty()) return best_600;
        if (!best_cap.empty()) return best_cap;
        if (!best_hdr.empty()) return best_hdr;
        if (!best_other.empty()) return best_other;
    }
    return "";
}

std::string resolve_steam_game_icon(const std::string &appid,
                                    const std::vector<fs::path> &steam_roots) {
    return resolve_steam_game_icon_impl(appid, steam_roots);
}

WindowsLinkInfo parse_windows_lnk(const fs::path &lnk_path, const fs::path &drive_c) {
    WindowsLinkInfo info;
    std::vector<uint8_t> buf;
    if (!read_file_bytes(lnk_path, buf, 4u * 1024u * 1024u) || buf.size() < 76) return info;

    uint32_t header_sz = read_u32le(buf.data());
    static constexpr uint8_t kShellLinkClsid[16] = {
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
    };
    if (header_sz != 0x4Cu || std::memcmp(buf.data() + 4, kShellLinkClsid, 16) != 0) return info;

    uint32_t link_flags = read_u32le(buf.data() + 0x14);
    info.icon_index = read_i32le(buf.data() + 0x38);
    size_t pos = 76;

    // 1. LinkTargetIDList
    if ((link_flags & 0x01u) != 0) {
        if (pos + 2 > buf.size()) return info;
        uint16_t idlist_sz = read_u16le(buf.data() + pos);
        pos += 2u + idlist_sz;
        if (pos > buf.size()) return info;
    }

    // 2. LinkInfo
    std::string link_info_path;
    if ((link_flags & 0x02u) != 0) {
        if (pos + 4 > buf.size()) return info;
        uint32_t li_sz = read_u32le(buf.data() + pos);
        if (li_sz < 28 || pos + li_sz > buf.size()) return info;
        uint32_t li_hdr_sz = read_u32le(buf.data() + pos + 4);
        uint32_t li_flags = read_u32le(buf.data() + pos + 8);
        if ((li_flags & 0x01u) != 0) {
            std::string base_path, common_suffix;
            if (li_hdr_sz >= 0x24u && li_hdr_sz <= li_sz) {
                uint32_t base_u_off = read_u32le(buf.data() + pos + 28);
                uint32_t suf_u_off = read_u32le(buf.data() + pos + 32);
                if (base_u_off > 0 && base_u_off < li_sz) {
                    base_path = decode_utf16le_fixed(buf.data() + pos + base_u_off, li_sz - base_u_off);
                }
                if (suf_u_off > 0 && suf_u_off < li_sz) {
                    common_suffix = decode_utf16le_fixed(buf.data() + pos + suf_u_off, li_sz - suf_u_off);
                }
            }
            if (base_path.empty()) {
                uint32_t base_a_off = read_u32le(buf.data() + pos + 16);
                uint32_t suf_a_off = read_u32le(buf.data() + pos + 24);
                if (base_a_off > 0 && base_a_off < li_sz) {
                    base_path = decode_ansi_fixed(buf.data() + pos + base_a_off, li_sz - base_a_off);
                }
                if (common_suffix.empty() && suf_a_off > 0 && suf_a_off < li_sz) {
                    common_suffix = decode_ansi_fixed(buf.data() + pos + suf_a_off, li_sz - suf_a_off);
                }
            }
            if (!base_path.empty()) {
                link_info_path = base_path;
                if (!common_suffix.empty()) {
                    if (link_info_path.back() != '\\' && link_info_path.back() != '/') link_info_path += '\\';
                    link_info_path += common_suffix;
                }
            }
        }
        pos += li_sz;
    }

    // 3. StringData (order fixed by MS-SHLLINK spec)
    const bool is_unicode = (link_flags & 0x80u) != 0;
    auto read_string_data = [&](std::string &out) -> bool {
        if (pos + 2 > buf.size()) return false;
        uint16_t chars = read_u16le(buf.data() + pos);
        pos += 2;
        size_t byte_len = static_cast<size_t>(chars) * (is_unicode ? 2u : 1u);
        if (pos + byte_len > buf.size()) return false;
        out = is_unicode ? decode_utf16le_fixed(buf.data() + pos, byte_len)
                         : decode_ansi_fixed(buf.data() + pos, byte_len);
        pos += byte_len;
        return true;
    };

    std::string name_str, rel_path_str, work_dir_str, args_str, icon_loc_str;
    if ((link_flags & 0x04u) != 0 && !read_string_data(name_str)) return info;
    if ((link_flags & 0x08u) != 0 && !read_string_data(rel_path_str)) return info;
    if ((link_flags & 0x10u) != 0 && !read_string_data(work_dir_str)) return info;
    if ((link_flags & 0x20u) != 0 && !read_string_data(args_str)) return info;
    if ((link_flags & 0x40u) != 0 && !read_string_data(icon_loc_str)) return info;

    // 4. ExtraData blocks
    std::string env_target_str, env_icon_str;
    while (pos + 4 <= buf.size()) {
        uint32_t blk_sz = read_u32le(buf.data() + pos);
        if (blk_sz < 4 || pos + blk_sz > buf.size()) break;
        if (blk_sz >= 8) {
            uint32_t sig = read_u32le(buf.data() + pos + 4);
            if ((sig == 0xA0000001u || sig == 0xA0000007u) && blk_sz >= 788) {
                std::string u = decode_utf16le_fixed(buf.data() + pos + 268, 520);
                std::string val = !u.empty() ? std::move(u) : decode_ansi_fixed(buf.data() + pos + 8, 260);
                if (sig == 0xA0000001u) env_target_str = std::move(val);
                else env_icon_str = std::move(val);
            }
        }
        pos += blk_sz;
    }

    auto resolve_cand = [&](const std::string &raw, const fs::path &rel_base) -> fs::path {
        if (raw.empty()) return {};
        return resolve_windows_path_ci(expand_windows_env(raw, lnk_path, drive_c), drive_c, rel_base);
    };

    const fs::path lnk_dir = lnk_path.parent_path();
    for (const std::string &cand : {link_info_path, env_target_str, rel_path_str}) {
        fs::path resolved = resolve_cand(cand, lnk_dir);
        if (!resolved.empty()) {
            info.target_path = resolved;
            break;
        }
    }
    if (!work_dir_str.empty()) {
        std::error_code ec;
        fs::path wd = resolve_cand(work_dir_str, lnk_dir);
        if (!wd.empty() && fs::is_directory(wd, ec)) info.working_dir = wd;
    }
    if (info.working_dir.empty() && !info.target_path.empty()) {
        info.working_dir = info.target_path.parent_path();
    }
    for (const std::string &cand : {env_icon_str, icon_loc_str}) {
        fs::path resolved = resolve_cand(cand, lnk_dir);
        if (!resolved.empty()) {
            info.icon_source = resolved;
            break;
        }
    }
    if (info.icon_source.empty()) info.icon_source = info.target_path;
    if (!info.target_path.empty() && lower_ascii(info.target_path.extension().string()) == ".exe") {
        info.wm_class = info.target_path.filename().string();
    }
    return info;
}

bool parse_windows_icon_spec(const std::string &spec,
                             const fs::path &drive_c,
                             fs::path &out_path,
                             int &out_index) {
    out_path.clear();
    out_index = 0;
    std::string s = trim_copy(spec);
    if (s.empty()) return false;

    std::string path_part;
    if (s.front() == '"') {
        size_t endq = s.find('"', 1);
        if (endq == std::string::npos) return false;
        path_part = s.substr(1, endq - 1);
        std::string tail = trim_copy(s.substr(endq + 1));
        if (tail.starts_with(",")) {
            tail = trim_copy(tail.substr(1));
            if (!tail.empty()) out_index = std::atoi(tail.c_str());
        }
    } else {
        size_t comma = s.rfind(',');
        if (comma != std::string::npos) {
            std::string tail = trim_copy(s.substr(comma + 1));
            char *endp = nullptr;
            long idx = std::strtol(tail.c_str(), &endp, 10);
            if (!tail.empty() && endp && *endp == '\0') {
                out_index = static_cast<int>(idx);
                path_part = trim_copy(s.substr(0, comma));
            } else {
                path_part = s;
            }
        } else {
            path_part = s;
        }
    }
    if (path_part.empty()) return false;
    std::string expanded = expand_windows_env(path_part, drive_c / "users", drive_c);
    out_path = resolve_windows_path_ci(expanded, drive_c, drive_c);
    return !out_path.empty();
}

std::string extract_windows_icon(const fs::path &source_path, int icon_index) {
    std::error_code ec;
    if (!fs::is_regular_file(source_path, ec)) return "";

    std::string ext = lower_ascii(source_path.extension().string());
    if (ext == ".png" || ext == ".svg") {
        return fs::weakly_canonical(source_path, ec).string();
    }
    if (ext != ".ico" && ext != ".exe" && ext != ".dll") {
        return "";
    }

    fs::path canon = fs::weakly_canonical(source_path, ec);
    if (canon.empty()) canon = source_path;
    auto mtime = fs::last_write_time(canon, ec);
    auto mtime_ns = ec ? 0LL : static_cast<long long>(mtime.time_since_epoch().count());
    auto fsize = fs::file_size(canon, ec);
    if (ec || fsize == 0) return "";

    const std::string key = canon.string() + "|" + std::to_string(mtime_ns) + "|" +
                            std::to_string(fsize) + "|" + std::to_string(icon_index);
    g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key.c_str(), -1);
    fs::path out_png = icon_cache_dir() / ("win-" + std::string(hash) + ".png");
    if (fs::is_regular_file(out_png, ec) && fs::file_size(out_png, ec) > 0) {
        return out_png.string();
    }

    std::vector<uint8_t> buf;
    if (!read_file_bytes(canon, buf, 128u * 1024u * 1024u)) return "";

    bool ok = false;
    if (ext == ".ico") {
        ok = extract_from_ico_bytes(buf, out_png);
    } else {
        ok = extract_from_pe_bytes(buf, icon_index, out_png);
    }
    if (ok && fs::is_regular_file(out_png, ec) && fs::file_size(out_png, ec) > 0) {
        return out_png.string();
    }
    return "";
}

std::string resolve_windows_lnk_icon(const fs::path &lnk_path,
                                     const fs::path &drive_c,
                                     WindowsLinkInfo *out_info) {
    WindowsLinkInfo info = parse_windows_lnk(lnk_path, drive_c);
    if (out_info) *out_info = info;
    if (info.icon_source.empty()) return "";
    std::string extracted = extract_windows_icon(info.icon_source, info.icon_index);
    if (!extracted.empty()) return extracted;
    if (!info.target_path.empty() && info.target_path != info.icon_source) {
        return extract_windows_icon(info.target_path, 0);
    }
    return "";
}

std::string resolve_executable_nearby_icon(const fs::path &exe_path, const std::string &slug) {
    std::error_code ec;
    if (exe_path.empty()) return "";
    std::string exe_ext = lower_ascii(exe_path.extension().string());
    if (exe_ext == ".exe" || exe_ext == ".ico" || exe_ext == ".dll") {
        std::string extracted = extract_windows_icon(exe_path, 0);
        if (!extracted.empty()) return extracted;
    }

    fs::path dir = exe_path.parent_path();
    std::string stem_low = lower_ascii(exe_path.stem().string());
    const std::vector<fs::path> probe_dirs = {dir, dir / "resources", dir / "icons"};
    std::string fallback;
    for (const auto &d : probe_dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto &ent : fs::directory_iterator(d, fs::directory_options::skip_permission_denied, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            std::string fn = ent.path().filename().string();
            std::string fn_low = lower_ascii(fn);
            std::string ext = lower_ascii(ent.path().extension().string());
            if (fn == ".DirIcon" || ext == ".png" || ext == ".svg") {
                if (!stem_low.empty() && fn_low.find(stem_low) != std::string::npos) {
                    return ent.path().string();
                }
                if (fn == ".DirIcon" || fn_low == "icon.png" || fn_low == "icon.svg" ||
                    fn_low == "logo.png" || fn_low == "logo.svg" || fn_low == "app.png" || fn_low == "app.svg") {
                    return ent.path().string();
                }
                if (fallback.empty() && fn_low.find("splash") == std::string::npos &&
                    fn_low.find("tray") == std::string::npos) {
                    fallback = ent.path().string();
                }
            }
        }
    }
    fs::path asar = dir / "resources/app.asar";
    if (fs::is_regular_file(asar, ec)) {
        std::string extracted = extract_asar_png_icon(asar, slug);
        if (!extracted.empty()) return extracted;
    }
    if (!fallback.empty()) return fallback;
    return "";
}

}  // namespace spinel::icons
