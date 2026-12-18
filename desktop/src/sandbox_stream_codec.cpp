#include "sandbox_stream_codec.hpp"
#include "ai/json_util.hpp"

#include <turbojpeg.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace sandbox_stream {

namespace {

uint64_t fnv1a_block(const uint8_t *ptr, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= ptr[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void write_u16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

bool read_u16(const uint8_t *p, size_t &off, size_t len, uint16_t &out) {
    if (off + 2 > len) return false;
    out = static_cast<uint16_t>((static_cast<uint16_t>(p[off]) << 8) | p[off + 1]);
    off += 2;
    return true;
}

bool encode_jpeg_rect(const uint8_t *frame_ptr,
                      int frame_stride,
                      int dst_w,
                      int dst_h,
                      bool need_key,
                      int rx,
                      int ry,
                      int rw,
                      int rh,
                      int quality,
                      std::vector<uint8_t> &out_packet) {
    if (!frame_ptr || rw <= 0 || rh <= 0 || rx < 0 || ry < 0 ||
        rx + rw > dst_w || ry + rh > dst_h) {
        return false;
    }
    tjhandle tj = tjInitCompress();
    if (!tj) return false;

    const uint8_t *src_ptr = frame_ptr + static_cast<size_t>(ry) * frame_stride + static_cast<size_t>(rx) * 4;
    unsigned char *jpeg_buf = nullptr;
    unsigned long jpeg_sz = 0;
    int q = std::clamp(quality, 35, 92);
    int rc = tjCompress2(tj, src_ptr, rw, frame_stride, rh, TJPF_BGRX,
                         &jpeg_buf, &jpeg_sz, TJSAMP_420, q, TJFLAG_FASTDCT);
    if (rc != 0 || !jpeg_buf || jpeg_sz == 0) {
        if (jpeg_buf) tjFree(jpeg_buf);
        tjDestroy(tj);
        return false;
    }

    out_packet.clear();
    out_packet.reserve(13 + jpeg_sz);
    write_u16(out_packet, static_cast<uint16_t>(dst_w));
    write_u16(out_packet, static_cast<uint16_t>(dst_h));
    uint8_t flags = FRAME_FLAG_JPEG_RECT | (need_key ? FRAME_FLAG_KEYFRAME : 0);
    out_packet.push_back(flags);
    write_u16(out_packet, static_cast<uint16_t>(rx));
    write_u16(out_packet, static_cast<uint16_t>(ry));
    write_u16(out_packet, static_cast<uint16_t>(rw));
    write_u16(out_packet, static_cast<uint16_t>(rh));
    out_packet.insert(out_packet.end(), jpeg_buf, jpeg_buf + jpeg_sz);

    tjFree(jpeg_buf);
    tjDestroy(tj);
    return true;
}

}  // namespace

bool encode_tile_frame(TileEncoderState &st,
                       const uint8_t *src_bgra,
                       int src_w,
                       int src_h,
                       int src_stride,
                       bool force_keyframe,
                       int target_max_w,
                       std::vector<uint8_t> &out_packet,
                       bool allow_jpeg,
                       int jpeg_quality) {
    if (!src_bgra || src_w <= 0 || src_h <= 0 || src_stride < src_w * 4) return false;

    int dst_w = src_w;
    int dst_h = src_h;
    if (target_max_w > 0 && src_w > target_max_w) {
        dst_w = target_max_w;
        dst_h = std::max(1, (src_h * dst_w) / src_w);
    }

    bool need_key = force_keyframe || (st.width != dst_w || st.height != dst_h);
    if (need_key) {
        st.width = dst_w;
        st.height = dst_h;
        st.prev_hashes.clear();
    }

    // Prepare scaled BGRA buffer (direct view if 1:1)
    std::vector<uint8_t> scaled;
    const uint8_t *frame_ptr = src_bgra;
    int frame_stride = src_stride;
    if (dst_w != src_w || dst_h != src_h) {
        scaled.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4);
        for (int y = 0; y < dst_h; ++y) {
            int sy = (y * src_h) / dst_h;
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(src_bgra + static_cast<size_t>(sy) * src_stride);
            uint32_t *drow = reinterpret_cast<uint32_t *>(scaled.data() + static_cast<size_t>(y) * dst_w * 4);
            for (int x = 0; x < dst_w; ++x) {
                int sx = (x * src_w) / dst_w;
                drow[x] = srow[sx];
            }
        }
        frame_ptr = scaled.data();
        frame_stride = dst_w * 4;
    }

    const int ts = st.tile_size;
    const int cols = (dst_w + ts - 1) / ts;
    const int rows = (dst_h + ts - 1) / ts;
    const int total_tiles = cols * rows;
    if (static_cast<int>(st.prev_hashes.size()) != total_tiles) {
        st.prev_hashes.assign(static_cast<size_t>(total_tiles), 0ULL);
        need_key = true;
    }

    std::vector<uint16_t> dirty_coords;
    dirty_coords.reserve(64 * 2);
    uint16_t changed_count = 0;
    int min_tx = cols, max_tx = -1;
    int min_ty = rows, max_ty = -1;

    for (int ty = 0; ty < rows; ++ty) {
        int y0 = ty * ts;
        int th = std::min(ts, dst_h - y0);
        for (int tx = 0; tx < cols; ++tx) {
            int x0 = tx * ts;
            int tw = std::min(ts, dst_w - x0);
            uint64_t h = 14695981039346656037ULL;
            for (int r = 0; r < th; ++r) {
                const uint8_t *rowp = frame_ptr + static_cast<size_t>(y0 + r) * frame_stride + static_cast<size_t>(x0) * 4;
                h ^= fnv1a_block(rowp, static_cast<size_t>(tw) * 4);
                h *= 1099511628211ULL;
            }
            size_t idx = static_cast<size_t>(ty * cols + tx);
            if (!need_key && st.prev_hashes[idx] == h) continue;
            st.prev_hashes[idx] = h;
            ++changed_count;
            dirty_coords.push_back(static_cast<uint16_t>(tx));
            dirty_coords.push_back(static_cast<uint16_t>(ty));
            min_tx = std::min(min_tx, tx);
            max_tx = std::max(max_tx, tx);
            min_ty = std::min(min_ty, ty);
            max_ty = std::max(max_ty, ty);
        }
    }

    if (changed_count == 0) return false;

    const int rx = need_key ? 0 : (min_tx * ts);
    const int ry = need_key ? 0 : (min_ty * ts);
    const int rx_end = need_key ? dst_w : std::min(dst_w, (max_tx + 1) * ts);
    const int ry_end = need_key ? dst_h : std::min(dst_h, (max_ty + 1) * ts);
    const int rw = std::max(1, rx_end - rx);
    const int rh = std::max(1, ry_end - ry);

    if (allow_jpeg &&
        (need_key || changed_count * 100 > total_tiles * 18 || changed_count > 64)) {
        if (encode_jpeg_rect(frame_ptr, frame_stride, dst_w, dst_h, need_key,
                             rx, ry, rw, rh, jpeg_quality, out_packet)) {
            ++st.frame_seq;
            return true;
        }
    }

    std::vector<uint8_t> raw_tiles;
    for (size_t i = 0; i < dirty_coords.size(); i += 2) {
        int tx = dirty_coords[i];
        int ty = dirty_coords[i + 1];
        int x0 = tx * ts;
        int y0 = ty * ts;
        int tw = std::min(ts, dst_w - x0);
        int th = std::min(ts, dst_h - y0);
        write_u16(raw_tiles, static_cast<uint16_t>(tx));
        write_u16(raw_tiles, static_cast<uint16_t>(ty));
        size_t old_sz = raw_tiles.size();
        raw_tiles.resize(old_sz + static_cast<size_t>(tw * th * 4));
        uint8_t *dst_p = raw_tiles.data() + old_sz;
        for (int r = 0; r < th; ++r) {
            const uint8_t *rowp = frame_ptr + static_cast<size_t>(y0 + r) * frame_stride + static_cast<size_t>(x0) * 4;
            std::memcpy(dst_p + static_cast<size_t>(r) * tw * 4, rowp, static_cast<size_t>(tw) * 4);
        }
    }

    uLongf comp_bound = compressBound(static_cast<uLong>(raw_tiles.size()));
    out_packet.clear();
    out_packet.reserve(13 + comp_bound);
    write_u16(out_packet, static_cast<uint16_t>(dst_w));
    write_u16(out_packet, static_cast<uint16_t>(dst_h));
    out_packet.push_back(need_key ? FRAME_FLAG_KEYFRAME : 0);
    write_u16(out_packet, static_cast<uint16_t>(ts));
    write_u16(out_packet, changed_count);
    // Uncompressed length (u32 BE)
    uint32_t raw_len = static_cast<uint32_t>(raw_tiles.size());
    out_packet.push_back(static_cast<uint8_t>((raw_len >> 24) & 0xFF));
    out_packet.push_back(static_cast<uint8_t>((raw_len >> 16) & 0xFF));
    out_packet.push_back(static_cast<uint8_t>((raw_len >> 8) & 0xFF));
    out_packet.push_back(static_cast<uint8_t>(raw_len & 0xFF));

    size_t hdr_sz = out_packet.size();
    out_packet.resize(hdr_sz + comp_bound);
    uLongf actual_comp = comp_bound;
    int zrc = compress2(out_packet.data() + hdr_sz, &actual_comp,
                        raw_tiles.data(), static_cast<uLong>(raw_tiles.size()), 1);
    if (zrc != Z_OK) return false;
    out_packet.resize(hdr_sz + actual_comp);

    if (allow_jpeg && out_packet.size() > 140u * 1024u) {
        std::vector<uint8_t> jpeg_pkt;
        if (encode_jpeg_rect(frame_ptr, frame_stride, dst_w, dst_h, need_key,
                             rx, ry, rw, rh, jpeg_quality, jpeg_pkt) &&
            jpeg_pkt.size() < out_packet.size()) {
            out_packet = std::move(jpeg_pkt);
        }
    }

    ++st.frame_seq;
    return true;
}

bool encode_tile_frame_with_budget(TileEncoderState &st,
                                   const uint8_t *src_bgra,
                                   int src_w,
                                   int src_h,
                                   int src_stride,
                                   bool force_keyframe,
                                   int requested_max_w,
                                   size_t max_packet_bytes,
                                   int &in_out_effective_max_w,
                                   std::vector<uint8_t> &out_packet,
                                   bool allow_jpeg,
                                   int jpeg_quality) {
    if (!src_bgra || src_w <= 0 || src_h <= 0 || src_stride < src_w * 4) return false;

    int w_target = (requested_max_w > 0) ? std::min(src_w, requested_max_w) : src_w;
    if (in_out_effective_max_w > 0 && in_out_effective_max_w < w_target) {
        w_target = in_out_effective_max_w;
    }

    if (!encode_tile_frame(st, src_bgra, src_w, src_h, src_stride, force_keyframe,
                           w_target, out_packet, allow_jpeg, jpeg_quality)) {
        return false;
    }
    if (max_packet_bytes == 0 || out_packet.size() <= max_packet_bytes) {
        return true;
    }

    if (allow_jpeg && jpeg_quality > 48) {
        int lower_q = std::max(44, jpeg_quality - 18);
        if (encode_tile_frame(st, src_bgra, src_w, src_h, src_stride, true,
                              w_target, out_packet, true, lower_q) &&
            out_packet.size() <= max_packet_bytes) {
            return true;
        }
    }

    static constexpr int kStepDownWidths[] = {2560, 1920, 1600, 1280, 960, 640};
    for (int cw : kStepDownWidths) {
        if (cw >= st.width) continue;
        if (encode_tile_frame(st, src_bgra, src_w, src_h, src_stride, true,
                              cw, out_packet, allow_jpeg, std::max(48, jpeg_quality - 10))) {
            in_out_effective_max_w = cw;
            if (out_packet.size() <= max_packet_bytes) {
                return true;
            }
        }
    }
    return !out_packet.empty();
}

bool decode_tile_frame(TileDecoderState &st, const uint8_t *packet, size_t len) {
    if (!packet || len < 13) return false;
    size_t off = 0;
    uint16_t w = 0, h = 0;
    if (!read_u16(packet, off, len, w) || !read_u16(packet, off, len, h)) return false;
    uint8_t flags = packet[off++];
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return false;

    if ((flags & FRAME_FLAG_JPEG_RECT) != 0) {
        uint16_t rx = 0, ry = 0, rw = 0, rh = 0;
        if (!read_u16(packet, off, len, rx) || !read_u16(packet, off, len, ry) ||
            !read_u16(packet, off, len, rw) || !read_u16(packet, off, len, rh)) {
            return false;
        }
        if (rw == 0 || rh == 0 || rx + rw > w || ry + rh > h || off >= len) return false;

        tjhandle tj = tjInitDecompress();
        if (!tj) return false;
        int jw = 0, jh = 0, jsub = 0, jcs = 0;
        const unsigned char *jdata = packet + off;
        unsigned long jsz = static_cast<unsigned long>(len - off);
        if (tjDecompressHeader3(tj, jdata, jsz, &jw, &jh, &jsub, &jcs) != 0 ||
            jw != static_cast<int>(rw) || jh != static_cast<int>(rh)) {
            tjDestroy(tj);
            return false;
        }

        if ((flags & FRAME_FLAG_KEYFRAME) || st.width != w || st.height != h ||
            st.bgra.size() != static_cast<size_t>(w) * h * 4) {
            st.width = w;
            st.height = h;
            st.bgra.assign(static_cast<size_t>(w) * h * 4, 0);
        }

        uint8_t *dst_ptr = st.bgra.data() + (static_cast<size_t>(ry) * w + rx) * 4;
        int rc = tjDecompress2(tj, jdata, jsz, dst_ptr, static_cast<int>(rw),
                               static_cast<int>(w) * 4, static_cast<int>(rh),
                               TJPF_BGRA, TJFLAG_FASTDCT);
        tjDestroy(tj);
        return rc == 0;
    }

    uint16_t ts = 0, count = 0;
    if (!read_u16(packet, off, len, ts) || !read_u16(packet, off, len, count)) return false;
    if (off + 4 > len || ts == 0) return false;
    uint32_t raw_len = (static_cast<uint32_t>(packet[off]) << 24) |
                       (static_cast<uint32_t>(packet[off + 1]) << 16) |
                       (static_cast<uint32_t>(packet[off + 2]) << 8) |
                       static_cast<uint32_t>(packet[off + 3]);
    off += 4;
    if (raw_len == 0 || raw_len > 64u * 1024u * 1024u) return false;

    std::vector<uint8_t> raw(raw_len);
    uLongf dst_len = raw_len;
    if (uncompress(raw.data(), &dst_len, packet + off, static_cast<uLong>(len - off)) != Z_OK ||
        dst_len != raw_len) {
        return false;
    }

    if ((flags & 1) || st.width != w || st.height != h ||
        st.bgra.size() != static_cast<size_t>(w) * h * 4) {
        st.width = w;
        st.height = h;
        st.bgra.assign(static_cast<size_t>(w) * h * 4, 0);
    }

    const int cols = (w + ts - 1) / ts;
    const int rows = (h + ts - 1) / ts;
    size_t roff = 0;
    for (uint16_t i = 0; i < count; ++i) {
        uint16_t tx = 0, ty = 0;
        if (!read_u16(raw.data(), roff, raw.size(), tx) ||
            !read_u16(raw.data(), roff, raw.size(), ty)) {
            return false;
        }
        if (tx >= cols || ty >= rows) return false;
        int x0 = tx * ts;
        int y0 = ty * ts;
        int tw = std::min(static_cast<int>(ts), w - x0);
        int th = std::min(static_cast<int>(ts), h - y0);
        size_t bytes = static_cast<size_t>(tw) * th * 4;
        if (roff + bytes > raw.size()) return false;
        for (int r = 0; r < th; ++r) {
            uint8_t *dst_row = st.bgra.data() + (static_cast<size_t>(y0 + r) * w + x0) * 4;
            std::memcpy(dst_row, raw.data() + roff + static_cast<size_t>(r) * tw * 4, static_cast<size_t>(tw) * 4);
        }
        roff += bytes;
    }
    return true;
}

bool convert_wl_shm_to_bgra(const uint8_t *src,
                            size_t src_buf_size,
                            uint32_t wl_fmt,
                            uint32_t w,
                            uint32_t h,
                            uint32_t src_stride,
                            bool y_invert,
                            uint8_t *dst_bgra,
                            uint32_t dst_stride) {
    if (!src || !dst_bgra || w == 0 || h == 0) return false;

    // Standard WL_SHM_FORMAT_* values (DRM FourCC / legacy ARGB=0, XRGB=1).
    constexpr uint32_t kFmtArgb8888 = 0u;
    constexpr uint32_t kFmtXrgb8888 = 1u;
    constexpr uint32_t kFmtAbgr8888 = 0x34324241u;
    constexpr uint32_t kFmtXbgr8888 = 0x34324258u;
    constexpr uint32_t kFmtRgba8888 = 0x34324152u;
    constexpr uint32_t kFmtRgbx8888 = 0x34325852u;
    constexpr uint32_t kFmtBgra8888 = 0x34324142u;
    constexpr uint32_t kFmtBgrx8888 = 0x34325842u;
    constexpr uint32_t kFmtRgb888 = 0x34324752u;    // [23:0] R:G:B LE => bytes [B, G, R]
    constexpr uint32_t kFmtBgr888 = 0x34324742u;    // [23:0] B:G:R LE => bytes [R, G, B]
    constexpr uint32_t kFmtXrgb2101010 = 0x30335258u;
    constexpr uint32_t kFmtArgb2101010 = 0x30335241u;
    constexpr uint32_t kFmtXbgr2101010 = 0x30334258u;
    constexpr uint32_t kFmtAbgr2101010 = 0x30334241u;

    size_t bpp = 0;
    if (wl_fmt == kFmtRgb888 || wl_fmt == kFmtBgr888) {
        bpp = 3;
    } else if (wl_fmt == kFmtArgb8888 || wl_fmt == kFmtXrgb8888 ||
               wl_fmt == kFmtAbgr8888 || wl_fmt == kFmtXbgr8888 ||
               wl_fmt == kFmtRgba8888 || wl_fmt == kFmtRgbx8888 ||
               wl_fmt == kFmtBgra8888 || wl_fmt == kFmtBgrx8888 ||
               wl_fmt == kFmtXrgb2101010 || wl_fmt == kFmtArgb2101010 ||
               wl_fmt == kFmtXbgr2101010 || wl_fmt == kFmtAbgr2101010) {
        bpp = 4;
    } else {
        return false;
    }

    const size_t min_src_row = static_cast<size_t>(w) * bpp;
    const size_t min_dst_row = static_cast<size_t>(w) * 4;
    if (src_stride < min_src_row || dst_stride < min_dst_row) return false;
    if (static_cast<size_t>(h - 1) > (SIZE_MAX - min_src_row) / std::max<uint32_t>(1, src_stride)) {
        return false;
    }
    const size_t required_src = static_cast<size_t>(h - 1) * src_stride + min_src_row;
    if (required_src > src_buf_size) return false;

    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t sy = y_invert ? (h - 1 - y) : y;
        const uint8_t *srow = src + static_cast<size_t>(sy) * src_stride;
        uint32_t *drow = reinterpret_cast<uint32_t *>(dst_bgra + static_cast<size_t>(y) * dst_stride);

        if (wl_fmt == kFmtArgb8888 || wl_fmt == kFmtXrgb8888) {
            const uint32_t *s32 = reinterpret_cast<const uint32_t *>(srow);
            for (uint32_t x = 0; x < w; ++x) {
                drow[x] = 0xFF000000u | (s32[x] & 0x00FFFFFFu);
            }
        } else if (wl_fmt == kFmtAbgr8888 || wl_fmt == kFmtXbgr8888) {
            const uint32_t *s32 = reinterpret_cast<const uint32_t *>(srow);
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t p = s32[x];
                drow[x] = 0xFF000000u | ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p & 0xFF0000u) >> 16);
            }
        } else if (wl_fmt == kFmtBgr888) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t *px = srow + static_cast<size_t>(x) * 3;
                drow[x] = 0xFF000000u | (static_cast<uint32_t>(px[0]) << 16) |
                          (static_cast<uint32_t>(px[1]) << 8) | static_cast<uint32_t>(px[2]);
            }
        } else if (wl_fmt == kFmtRgb888) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t *px = srow + static_cast<size_t>(x) * 3;
                drow[x] = 0xFF000000u | (static_cast<uint32_t>(px[2]) << 16) |
                          (static_cast<uint32_t>(px[1]) << 8) | static_cast<uint32_t>(px[0]);
            }
        } else if (wl_fmt == kFmtRgba8888 || wl_fmt == kFmtRgbx8888) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t *px = srow + static_cast<size_t>(x) * 4;
                drow[x] = 0xFF000000u | (static_cast<uint32_t>(px[3]) << 16) |
                          (static_cast<uint32_t>(px[2]) << 8) | static_cast<uint32_t>(px[1]);
            }
        } else if (wl_fmt == kFmtBgra8888 || wl_fmt == kFmtBgrx8888) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t *px = srow + static_cast<size_t>(x) * 4;
                drow[x] = 0xFF000000u | (static_cast<uint32_t>(px[1]) << 16) |
                          (static_cast<uint32_t>(px[2]) << 8) | static_cast<uint32_t>(px[3]);
            }
        } else if (wl_fmt == kFmtXrgb2101010 || wl_fmt == kFmtArgb2101010) {
            const uint32_t *s32 = reinterpret_cast<const uint32_t *>(srow);
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t p = s32[x];
                drow[x] = 0xFF000000u | (((p >> 22) & 0xFFu) << 16) |
                          (((p >> 12) & 0xFFu) << 8) | ((p >> 2) & 0xFFu);
            }
        } else {
            const uint32_t *s32 = reinterpret_cast<const uint32_t *>(srow);
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t p = s32[x];
                drow[x] = 0xFF000000u | (((p >> 2) & 0xFFu) << 16) |
                          (((p >> 12) & 0xFFu) << 8) | ((p >> 22) & 0xFFu);
            }
        }
    }
    return true;
}

namespace {

bool is_safe_wl_output_name(const std::string &name) {
    if (name.empty() || name.size() > 64 || name.front() == '-') return false;
    for (unsigned char c : name) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') continue;
        return false;
    }
    return true;
}

}  // namespace

std::vector<WlrRandrOutputInfo> parse_wlr_randr_outputs_json(const std::string &json_str) {
    std::vector<WlrRandrOutputInfo> out;
    spinel::ai::json_parse_array_str(json_str, [&](const std::string &elem) {
        WlrRandrOutputInfo info;
        std::string modes_raw;
        spinel::ai::json_parse_object_str(
            elem, [&](const std::string &k, const std::string &val, const std::string &raw) {
                if (k == "name") info.name = val;
                else if (k == "enabled") info.enabled = spinel::ai::json_scalar_bool(val, false);
                else if (k == "modes" && !raw.empty() && raw.front() == '[') modes_raw = raw;
            });
        if (!modes_raw.empty()) {
            spinel::ai::json_parse_array_str(modes_raw, [&](const std::string &mode_obj) {
                bool is_cur = false;
                int mw = 0;
                int mh = 0;
                spinel::ai::json_parse_object_str(
                    mode_obj, [&](const std::string &mk, const std::string &mv, const std::string &) {
                        if (mk == "current") is_cur = spinel::ai::json_scalar_bool(mv, false);
                        else if (mk == "width") mw = static_cast<int>(spinel::ai::json_scalar_i64(mv, 0));
                        else if (mk == "height") mh = static_cast<int>(spinel::ai::json_scalar_i64(mv, 0));
                    });
                if (is_cur && mw > 0 && mh > 0) {
                    info.current_w = mw;
                    info.current_h = mh;
                }
            });
        }
        if (!info.name.empty()) out.push_back(std::move(info));
    });
    return out;
}

std::vector<std::string> select_disabled_outputs_to_wake(const std::vector<WlrRandrOutputInfo> &outputs) {
    for (const auto &o : outputs) {
        if (o.enabled) return {};
    }
    std::vector<std::string> wake;
    for (const auto &o : outputs) {
        if (!o.enabled && is_safe_wl_output_name(o.name)) {
            wake.push_back(o.name);
        }
    }
    return wake;
}

bool is_virtual_fallback_output_name(const std::string &name) {
    return name.rfind("NOOP-", 0) == 0 || name.rfind("HEADLESS-", 0) == 0;
}

}  // namespace sandbox_stream
