#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sandbox_stream {

enum MsgType : uint8_t {
    MSG_FRAME_TILE = 1,
    MSG_MOUSE_MOVE = 2,
    MSG_MOUSE_BTN  = 3,
    MSG_MOUSE_AXIS = 4,
    MSG_KEY_EVENT  = 5,
    MSG_SET_MODE   = 6,   // [0]: 0=preview, 1=takeover; optional [1..2]: u16 BE max_w (0=auto)
    MSG_CLIP_TEXT  = 7,   // bidirectional UTF-8 clipboard text
    MSG_LAUNCH_APP = 8,
    MSG_KEYFRAME_REQ = 9,
    MSG_BYE        = 10,
    MSG_AI_STATE   = 11,
    MSG_AI_ACTION  = 12,
    MSG_SESSION_CONFIG = 13, // payload[0]: 0=sandbox, 1=host desktop
    MSG_SESSION_ERROR  = 14, // UTF-8 error message from host before close
    MSG_DISPLAY_LIST   = 15, // host -> client UTF-8 JSON array of available outputs
    MSG_SELECT_DISPLAY = 16, // client -> host payload[0]: output index (0..N-1)
    MSG_KEEPALIVE      = 17, // bidirectional empty keepalive for UDP liveness detection
};

constexpr uint8_t SESSION_CAP_JPEG_RECT = 0x01;
constexpr uint8_t FRAME_FLAG_KEYFRAME   = 0x01;
constexpr uint8_t FRAME_FLAG_JPEG_RECT  = 0x02;

struct TileEncoderState {
    int width = 0;
    int height = 0;
    int tile_size = 64;
    std::vector<uint64_t> prev_hashes;
    uint32_t frame_seq = 0;

    void reset() {
        width = 0;
        height = 0;
        prev_hashes.clear();
    }
};

struct TileDecoderState {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;  // width * height * 4

    void reset() {
        width = 0;
        height = 0;
        bgra.clear();
    }
};

// Encodes BGRA32 input frame (optionally downscaled to preview_max_w) into a zlib-compressed dirty-tile packet.
// Returns false if 0 tiles changed (idle screen -> send 0 bytes!).
bool encode_tile_frame(TileEncoderState &st,
                       const uint8_t *src_bgra,
                       int src_w,
                       int src_h,
                       int src_stride,
                       bool force_keyframe,
                       int target_max_w,
                       std::vector<uint8_t> &out_packet,
                       bool allow_jpeg = false,
                       int jpeg_quality = 74);

// Encodes BGRA32 frame while honoring an upper packet byte budget by stepping down quality/resolution cleanly.
// Updates in_out_effective_max_w across ticks to avoid keyframe thrashing on unchanged/delta frames.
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
                                   bool allow_jpeg = false,
                                   int jpeg_quality = 74);

// Decodes MSG_FRAME_TILE packet into TileDecoderState::bgra.
bool decode_tile_frame(TileDecoderState &st, const uint8_t *packet, size_t len);

// Converts a Wayland wl_shm frame buffer (`wl_fmt` = WL_SHM_FORMAT_*) into 32-bit
// little-endian BGRA/RGB24 (`0xAARRGGBB`, opaque alpha) with strict bounds checking.
// Supports 32-bit (ARGB/XRGB/ABGR/XBGR/RGBA/RGBX/BGRA/BGRX8888), 24-bit (BGR888/RGB888),
// and 30-bit (XRGB2101010/ARGB2101010/XBGR2101010/ABGR2101010).
bool convert_wl_shm_to_bgra(const uint8_t *src,
                            size_t src_buf_size,
                            uint32_t wl_fmt,
                            uint32_t w,
                            uint32_t h,
                            uint32_t src_stride,
                            bool y_invert,
                            uint8_t *dst_bgra,
                            uint32_t dst_stride);

struct WlrRandrOutputInfo {
    std::string name;
    bool enabled = false;
    int current_w = 0;
    int current_h = 0;
};

std::vector<WlrRandrOutputInfo> parse_wlr_randr_outputs_json(const std::string &json_str);
std::vector<std::string> select_disabled_outputs_to_wake(const std::vector<WlrRandrOutputInfo> &outputs);
bool is_virtual_fallback_output_name(const std::string &name);

}  // namespace sandbox_stream
