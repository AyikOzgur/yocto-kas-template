#pragma once
#include <cstdint>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

/// H.264 / H.265 encoder on the Rockchip VEPU through MPP (vendor kernel, /dev/mpp_service).
/// YUYV (or UYVY) dma-bufs are imported into MPP once and reused (no copy, no conversion).
/// Low latency setup: no B frames, one packet per frame, SPS/PPS(/VPS) before every IDR
/// so a receiver can join at any keyframe.
class MppEncoder {
public:
    /** @param hevc H.265 instead of H.264.
     *  @param bitrate_kbps Constant bitrate target.
     *  @param gop Frames between IDR frames (join / recovery time), 0: one second.
     */
    MppEncoder(bool hevc, int bitrate_kbps, int gop)
        : m_hevc(hevc), m_bitrate_kbps(bitrate_kbps), m_gop(gop) {}
    ~MppEncoder();

    /** @brief Open for width x height packed 4:2:2 input (stride width * 2).
     *  @param fourcc FOURCC_YUYV or FOURCC_UYVY (FrameHeader.h).
     *  @param fps Input frame rate, for rate control.
     */
    bool open(int width, int height, uint32_t fourcc, int fps);
    void close();
    bool isOpen() const { return m_ctx != nullptr; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    uint32_t fourcc() const { return m_fourcc; }
    int fps() const { return m_fps; }

    /// Encode the next frame as IDR, e.g. for a receiver that just joined.
    void requestKeyframe();

    /// Change the constant bitrate target, also while encoding.
    void setBitrate(int kbps);
    int bitrate() const { return m_bitrate_kbps; }

    /// H.265 instead of H.264. Closes the encoder when it changes: the next open() uses it.
    void setCodec(bool hevc);
    bool hevc() const { return m_hevc; }

    /// Frames between IDR frames, 0: one second. Also while encoding, the next GOP uses it.
    void setGop(int gop);
    /// The GOP in use (0 resolved to the frame rate), 0 while closed.
    int gop() const { return m_ctx ? (m_gop > 0 ? m_gop : m_fps) : 0; }

    /** @brief Encode one frame, blocks until the hardware is done.
     *  @param dma_buf_fd YUYV frame, the caller keeps ownership.
     *  @param length Size of the frame in bytes.
     *  @return Annex-B access unit, valid until the next call. Empty on error, the
     *          encoder is closed then and must be opened again.
     */
    const std::vector<uint8_t> &encode(int dma_buf_fd, uint32_t length);

private:
    struct Imported {
        int fd;         // our dup, MPP uses the fd as is and does not take ownership
        void *buffer;   // MppBuffer
    };

    bool m_hevc;
    int m_bitrate_kbps;
    int m_gop;
    int m_fps{0};
    uint32_t m_fourcc{0};
    void *m_ctx{nullptr}; // MppCtx
    void *m_mpi{nullptr}; // MppApi *
    int m_width{0};
    int m_height{0};
    // Imported input buffers keyed by dma-buf inode, a new fd arrives per frame.
    std::unordered_map<ino_t, Imported> m_buffers;
    std::vector<uint8_t> m_stream;

    void releaseBuffers();
};
