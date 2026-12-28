#include "GpuHevc.h"
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dxva.h>
#include <libheif/heif.h>
#include <libheif/heif_plugin.h>
#include <libde265/de265.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

// Decodes HEVC stills with the graphics card's video decoder, as a libheif plugin.
// Anything outside plain 8-bit 4:2:0 intra pictures is refused, and the caller falls back to libde265.

namespace {

// ─── Bitstream headers ───────────────────────────────────────────────────────

class BitReader
{
    std::vector<uint8_t> m_data;
    size_t m_bit = 0;
    bool   m_ok  = true;
public:
    BitReader(const uint8_t* nal, size_t size)
    {
        // Skip the 2-byte NAL header and drop emulation prevention bytes
        int zeros = 0;
        for (size_t i = 2; i < size; ++i)
        {
            if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
            zeros = nal[i] ? 0 : zeros + 1;
            m_data.push_back(nal[i]);
        }
    }
    bool ok() const { return m_ok; }
    uint32_t u(int n)
    {
        uint32_t v = 0;
        for (; n > 0; --n, ++m_bit)
        {
            if (m_bit / 8 >= m_data.size()) { m_ok = false; return 0; }
            v = v << 1 | (m_data[m_bit / 8] >> (7 - m_bit % 8) & 1);
        }
        return v;
    }
    void skip(int n) { for (; n > 0; n -= 32) u((std::min)(n, 32)); }
    uint32_t ue(uint32_t limit)
    {
        int zeros = 0;
        while (m_ok && !u(1)) if (++zeros > 31) m_ok = false;
        if (!m_ok) return 0;
        const uint32_t v = (1u << zeros) - 1 + (zeros ? u(zeros) : 0);
        if (v > limit) m_ok = false;
        return m_ok ? v : 0;
    }
    int se(int limit)
    {
        const uint32_t v = ue(uint32_t(limit) * 2);
        return v & 1 ? int(v / 2 + 1) : -int(v / 2);
    }
};

struct Headers
{
    DXVA_PicParams_HEVC pp{};
    DXVA_Qmatrix_HEVC   qm{};
    uint32_t width = 0, height = 0;                       // coded size
    uint32_t cropL = 0, cropR = 0, cropT = 0, cropB = 0;  // in chroma samples
    bool haveSps = false, havePps = false, grey = false;
    bool usualColour = false;   // full range, BT.601 or unspecified matrix
};

// Table 7-6 of the HEVC specification, in scan order
constexpr UCHAR kIntra8x8[64] = {
    16,16,16,16,16,16,16,16,16,16,17,16,17,16,17,18,17,18,18,17,18,21,19,20,21,20,19,21,24,22,22,24,
    24,22,22,24,25,25,27,30,27,25,25,29,31,35,35,31,29,36,41,44,41,36,47,54,54,47,65,70,65,88,88,115 };
constexpr UCHAR kInter8x8[64] = {
    16,16,16,16,16,16,16,16,16,16,17,17,17,17,17,18,18,18,18,18,18,20,20,20,20,20,20,20,24,24,24,24,
    24,24,24,24,25,25,25,25,25,25,25,28,28,28,28,28,28,33,33,33,33,33,41,41,41,41,54,54,54,71,71,91 };

UCHAR* ScalingList(DXVA_Qmatrix_HEVC& q, int size, int i)
{
    return size == 0 ? q.ucScalingLists0[i] : size == 1 ? q.ucScalingLists1[i] : size == 2 ? q.ucScalingLists2[i] : q.ucScalingLists3[i];
}
UCHAR* ScalingDc(DXVA_Qmatrix_HEVC& q, int size, int i)
{
    return size == 2 ? &q.ucScalingListDCCoefSizeID2[i] : size == 3 ? &q.ucScalingListDCCoefSizeID3[i] : nullptr;
}

void DefaultScalingList(DXVA_Qmatrix_HEVC& q, int size, int i)
{
    if (size == 0) memset(ScalingList(q, size, i), 16, 16);
    else           memcpy(ScalingList(q, size, i), i < (size == 3 ? 1 : 3) ? kIntra8x8 : kInter8x8, 64);
    if (UCHAR* dc = ScalingDc(q, size, i)) *dc = 16;
}

void ParseScalingLists(BitReader& b, DXVA_Qmatrix_HEVC& q)
{
    for (int size = 0; size < 4; ++size)
        for (int i = 0; i < (size == 3 ? 2 : 6) && b.ok(); ++i)
        {
            const int count = size == 0 ? 16 : 64;
            UCHAR* list = ScalingList(q, size, i);
            UCHAR* dc   = ScalingDc(q, size, i);
            if (!b.u(1))
            {
                const uint32_t back = b.ue(uint32_t(i));
                if (!back) { DefaultScalingList(q, size, i); continue; }
                memcpy(list, ScalingList(q, size, i - int(back)), count);
                if (dc) *dc = *ScalingDc(q, size, i - int(back));
                continue;
            }
            int next = 8;
            if (dc) *dc = UCHAR(next = b.se(247) + 8);
            for (int k = 0; k < count; ++k) list[k] = UCHAR(next = (next + b.se(128) + 256) & 255);
        }
}

// Only read to find what follows: an IDR picture has no references
void SkipReferenceSets(BitReader& b, uint32_t count)
{
    uint32_t previous = 0;
    for (uint32_t i = 0; i < count && b.ok(); ++i)
    {
        uint32_t deltas = 0;
        if (i && b.u(1))
        {
            b.u(1);
            b.ue(32767);
            for (uint32_t j = 0; j <= previous; ++j)
                if (b.u(1) || b.u(1)) ++deltas;
        }
        else
        {
            const uint32_t before = b.ue(16);
            deltas = before + b.ue(16);
            for (uint32_t j = 0; j < deltas; ++j) { b.ue(32767); b.u(1); }
        }
        previous = deltas;
    }
}

bool ParseSps(const uint8_t* nal, size_t size, Headers& h)
{
    BitReader b(nal, size);
    auto& p = h.pp;
    b.u(4);
    const uint32_t subLayers = b.u(3);
    b.u(1);
    b.u(3);
    const uint32_t profile = b.u(5);
    b.skip(80 + 8);
    if (subLayers)
    {
        bool profilePresent[8] = {}, levelPresent[8] = {};
        for (uint32_t i = 0; i < 8; ++i)
        {
            const bool a = b.u(1), l = b.u(1);
            if (i < subLayers) { profilePresent[i] = a; levelPresent[i] = l; }
        }
        for (uint32_t i = 0; i < subLayers; ++i) b.skip((profilePresent[i] ? 88 : 0) + (levelPresent[i] ? 8 : 0));
    }
    b.ue(15);
    p.chroma_format_idc = b.ue(3);
    h.grey = p.chroma_format_idc == 0;
    if (p.chroma_format_idc != 1 || (profile != 1 && profile != 3)) return false;
    h.width  = b.ue(16384);
    h.height = b.ue(16384);
    if (b.u(1)) { h.cropL = b.ue(8192); h.cropR = b.ue(8192); h.cropT = b.ue(8192); h.cropB = b.ue(8192); }
    if (b.ue(8) != 0 || b.ue(8) != 0) return false;  // 8-bit only
    p.log2_max_pic_order_cnt_lsb_minus4 = b.ue(12);
    for (uint32_t i = b.u(1) ? 0 : subLayers; i <= subLayers; ++i)
    {
        p.sps_max_dec_pic_buffering_minus1 = UCHAR(b.ue(15));
        b.ue(15);
        b.ue(0xFFFFFFFE);
    }
    p.log2_min_luma_coding_block_size_minus3   = UCHAR(b.ue(3));
    p.log2_diff_max_min_luma_coding_block_size = UCHAR(b.ue(3));
    p.log2_min_transform_block_size_minus2     = UCHAR(b.ue(3));
    p.log2_diff_max_min_transform_block_size   = UCHAR(b.ue(3));
    p.max_transform_hierarchy_depth_inter      = UCHAR(b.ue(4));
    p.max_transform_hierarchy_depth_intra      = UCHAR(b.ue(4));
    p.scaling_list_enabled_flag = b.u(1);
    for (int s = 0; s < 4; ++s)
        for (int i = 0; i < (s == 3 ? 2 : 6); ++i) DefaultScalingList(h.qm, s, i);
    if (p.scaling_list_enabled_flag && b.u(1)) ParseScalingLists(b, h.qm);
    p.amp_enabled_flag                    = b.u(1);
    p.sample_adaptive_offset_enabled_flag = b.u(1);
    p.pcm_enabled_flag                    = b.u(1);
    if (p.pcm_enabled_flag)
    {
        p.pcm_sample_bit_depth_luma_minus1             = b.u(4);
        p.pcm_sample_bit_depth_chroma_minus1           = b.u(4);
        p.log2_min_pcm_luma_coding_block_size_minus3   = b.ue(2);
        p.log2_diff_max_min_pcm_luma_coding_block_size = b.ue(2);
        p.pcm_loop_filter_disabled_flag                = b.u(1);
    }
    p.num_short_term_ref_pic_sets = UCHAR(b.ue(64));
    SkipReferenceSets(b, p.num_short_term_ref_pic_sets);
    p.long_term_ref_pics_present_flag = b.u(1);
    if (p.long_term_ref_pics_present_flag)
    {
        p.num_long_term_ref_pics_sps = UCHAR(b.ue(32));
        for (int i = 0; i < p.num_long_term_ref_pics_sps; ++i) b.u(p.log2_max_pic_order_cnt_lsb_minus4 + 4 + 1);
    }
    p.sps_temporal_mvp_enabled_flag       = b.u(1);
    p.strong_intra_smoothing_enabled_flag = b.u(1);
    if (!b.ok()) return false;

    if (b.u(1))  // VUI
    {
        if (b.u(1) && b.u(8) == 255) b.u(32);
        if (b.u(1)) b.u(1);
        if (b.u(1))
        {
            b.u(3);
            const bool full = b.u(1);
            uint32_t matrix = 2;
            if (b.u(1)) { b.u(16); matrix = b.u(8); }
            h.usualColour = b.ok() && full && (matrix == 2 || matrix == 5 || matrix == 6);
        }
    }

    const uint32_t minCb = 8u << p.log2_min_luma_coding_block_size_minus3;
    if (!h.width || !h.height || h.width % minCb || h.height % minCb) return false;
    if ((h.cropL + h.cropR) * 2 >= h.width || (h.cropT + h.cropB) * 2 >= h.height) return false;
    if (p.log2_min_luma_coding_block_size_minus3 + p.log2_diff_max_min_luma_coding_block_size > 3) return false;
    p.PicWidthInMinCbsY  = USHORT(h.width / minCb);
    p.PicHeightInMinCbsY = USHORT(h.height / minCb);
    return true;
}

bool ParsePps(const uint8_t* nal, size_t size, Headers& h)
{
    BitReader b(nal, size);
    auto& p = h.pp;
    b.ue(63);
    b.ue(15);
    p.dependent_slice_segments_enabled_flag = b.u(1);
    p.output_flag_present_flag              = b.u(1);
    p.num_extra_slice_header_bits           = b.u(3);
    p.sign_data_hiding_enabled_flag         = b.u(1);
    p.cabac_init_present_flag               = b.u(1);
    p.num_ref_idx_l0_default_active_minus1  = UCHAR(b.ue(14));
    p.num_ref_idx_l1_default_active_minus1  = UCHAR(b.ue(14));
    p.init_qp_minus26                       = CHAR(b.se(26));
    p.constrained_intra_pred_flag           = b.u(1);
    p.transform_skip_enabled_flag           = b.u(1);
    p.cu_qp_delta_enabled_flag              = b.u(1);
    if (p.cu_qp_delta_enabled_flag) p.diff_cu_qp_delta_depth = UCHAR(b.ue(3));
    p.pps_cb_qp_offset                         = CHAR(b.se(12));
    p.pps_cr_qp_offset                         = CHAR(b.se(12));
    p.pps_slice_chroma_qp_offsets_present_flag = b.u(1);
    p.weighted_pred_flag                       = b.u(1);
    p.weighted_bipred_flag                     = b.u(1);
    p.transquant_bypass_enabled_flag           = b.u(1);
    p.tiles_enabled_flag                       = b.u(1);
    p.entropy_coding_sync_enabled_flag         = b.u(1);
    if (p.tiles_enabled_flag)
    {
        p.num_tile_columns_minus1 = UCHAR(b.ue(18));
        p.num_tile_rows_minus1    = UCHAR(b.ue(20));
        p.uniform_spacing_flag    = b.u(1);
        if (!p.uniform_spacing_flag)
        {
            for (int i = 0; i < p.num_tile_columns_minus1; ++i) p.column_width_minus1[i] = USHORT(b.ue(4096));
            for (int i = 0; i < p.num_tile_rows_minus1; ++i)    p.row_height_minus1[i]   = USHORT(b.ue(4096));
        }
        p.loop_filter_across_tiles_enabled_flag = b.u(1);
    }
    p.pps_loop_filter_across_slices_enabled_flag = b.u(1);
    if (b.u(1))
    {
        p.deblocking_filter_override_enabled_flag = b.u(1);
        p.pps_deblocking_filter_disabled_flag     = b.u(1);
        if (!p.pps_deblocking_filter_disabled_flag)
        {
            p.pps_beta_offset_div2 = CHAR(b.se(6));
            p.pps_tc_offset_div2   = CHAR(b.se(6));
        }
    }
    if (b.u(1)) ParseScalingLists(b, h.qm);
    p.lists_modification_present_flag            = b.u(1);
    p.log2_parallel_merge_level_minus2           = UCHAR(b.ue(4));
    p.slice_segment_header_extension_present_flag = b.u(1);
    return b.ok();
}

// ─── Direct3D 11 video decoder ───────────────────────────────────────────────

template <class T> void Drop(T*& p) { if (p) p->Release(); p = nullptr; }

class Gpu
{
    ID3D11Device*        m_dev  = nullptr;
    ID3D11DeviceContext* m_ctx  = nullptr;
    ID3D11VideoDevice*   m_vdev = nullptr;
    ID3D11VideoContext*  m_vctx = nullptr;

    // Kept between pictures: the tiles of a photo, and most photos in a folder, share one size
    UINT m_w = 0, m_h = 0;
    ID3D11VideoDecoder*           m_dec     = nullptr;
    ID3D11VideoDecoderOutputView* m_view    = nullptr;
    ID3D11Texture2D*              m_tex     = nullptr;
    ID3D11Texture2D*              m_staging = nullptr;
    UINT m_report = 0;

    void DropPicture() { Drop(m_view); Drop(m_dec); Drop(m_tex); Drop(m_staging); m_w = m_h = 0; }

    bool Alive()
    {
        if (m_vctx) return m_dev->GetDeviceRemovedReason() == S_OK || (Close(), false);
        return false;
    }

    void Close()
    {
        DropPicture();
        Drop(m_vctx); Drop(m_vdev); Drop(m_ctx); Drop(m_dev);
    }

    bool Prepare(UINT w, UINT h)
    {
        if (m_w == w && m_h == h) return true;
        DropPicture();
        D3D11_VIDEO_DECODER_DESC desc = { D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, w, h, DXGI_FORMAT_NV12 };
        UINT count = 0;
        if (FAILED(m_vdev->GetVideoDecoderConfigCount(&desc, &count))) return false;
        for (UINT i = 0; i < count && !m_dec; ++i)
        {
            D3D11_VIDEO_DECODER_CONFIG cfg{};
            if (SUCCEEDED(m_vdev->GetVideoDecoderConfig(&desc, i, &cfg)) && cfg.ConfigBitstreamRaw == 1)
                m_vdev->CreateVideoDecoder(&desc, &cfg, &m_dec);
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width  = (w + 127) & ~127u;
        td.Height = (h + 127) & ~127u;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format    = DXGI_FORMAT_NV12;
        td.BindFlags = D3D11_BIND_DECODER;
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vd = { D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, D3D11_VDOV_DIMENSION_TEXTURE2D };
        if (!m_dec || FAILED(m_dev->CreateTexture2D(&td, nullptr, &m_tex))
            || FAILED(m_vdev->CreateVideoDecoderOutputView(m_tex, &vd, &m_view)))
        {
            DropPicture();
            return false;
        }
        td.BindFlags      = 0;
        td.Usage          = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &m_staging))) { DropPicture(); return false; }
        m_w = w; m_h = h;
        return true;
    }

    bool Fill(D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void* data, UINT size)
    {
        void* dst = nullptr;
        UINT  cap = 0;
        if (FAILED(m_vctx->GetDecoderBuffer(m_dec, type, &cap, &dst))) return false;
        const bool fits = cap >= size;
        if (fits) memcpy(dst, data, size);
        return SUCCEEDED(m_vctx->ReleaseDecoderBuffer(m_dec, type)) && fits;
    }

public:
    std::mutex mutex;

    // On laptops the integrated chip needs half the CPU time of the discrete card and leaves that one asleep
    bool Open()
    {
        IDXGIFactory6* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Open(nullptr);
        bool ok = false;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; !ok && SUCCEEDED(factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&adapter))); ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            ok = !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && Open(adapter);
            adapter->Release();
        }
        factory->Release();
        return ok;
    }

    bool Open(IDXGIAdapter* adapter)
    {
        const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        BOOL ok = FALSE;
        if (FAILED(D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                                     D3D11_SDK_VERSION, &m_dev, nullptr, &m_ctx))
            || FAILED(m_dev->QueryInterface(IID_PPV_ARGS(&m_vdev)))
            || FAILED(m_vdev->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, DXGI_FORMAT_NV12, &ok)) || !ok
            || FAILED(m_ctx->QueryInterface(IID_PPV_ARGS(&m_vctx))))
        {
            Close();
            return false;
        }
        return true;
    }

    // Calls use(mapped) with the NV12 picture on success; the caller holds the mutex.
    template <class Use> bool Decode(Headers& h, const std::vector<std::vector<uint8_t>>& slices, Use&& use)
    {
        if (!Alive() || !Prepare(h.width, h.height)) return false;

        auto& p = h.pp;
        p.CurrPic.bPicEntry = 0;
        p.IrapPicFlag = p.IdrPicFlag = p.IntraPicFlag = 1;
        for (auto& r : p.RefPicList) r.bPicEntry = 0xFF;
        memset(p.RefPicSetStCurrBefore, 0xFF, sizeof(p.RefPicSetStCurrBefore));
        memset(p.RefPicSetStCurrAfter,  0xFF, sizeof(p.RefPicSetStCurrAfter));
        memset(p.RefPicSetLtCurr,       0xFF, sizeof(p.RefPicSetLtCurr));
        p.StatusReportFeedbackNumber = ++m_report;

        std::vector<uint8_t> bits;
        std::vector<DXVA_Slice_HEVC_Short> ctl;
        for (const auto& s : slices)
        {
            DXVA_Slice_HEVC_Short c{};
            c.BSNALunitDataLocation = UINT(bits.size());
            c.SliceBytesInBuffer    = UINT(s.size() + 3);
            ctl.push_back(c);
            bits.insert(bits.end(), { 0, 0, 1 });
            bits.insert(bits.end(), s.begin(), s.end());
        }
        const size_t pad = (128 - bits.size() % 128) % 128;
        bits.resize(bits.size() + pad);
        ctl.back().SliceBytesInBuffer += UINT(pad);

        HRESULT hr = E_PENDING;
        for (int i = 0; i < 100 && hr == E_PENDING; ++i)
            if ((hr = m_vctx->DecoderBeginFrame(m_dec, m_view, 0, nullptr)) == E_PENDING) Sleep(1);
        if (FAILED(hr)) return false;

        D3D11_VIDEO_DECODER_BUFFER_DESC sent[4]{};
        UINT count = 0;
        auto send = [&](D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void* data, size_t size)
        {
            sent[count].BufferType = type;
            sent[count++].DataSize = UINT(size);
            return Fill(type, data, UINT(size));
        };
        bool ok = send(D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &p, sizeof(p))
               && (!p.scaling_list_enabled_flag || send(D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, &h.qm, sizeof(h.qm)))
               && send(D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, bits.data(), bits.size())
               && send(D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, ctl.data(), ctl.size() * sizeof(ctl[0]))
               && SUCCEEDED(m_vctx->SubmitDecoderBuffers(m_dec, count, sent));
        ok = SUCCEEDED(m_vctx->DecoderEndFrame(m_dec)) && ok;
        if (!ok) return false;

        m_ctx->CopyResource(m_staging, m_tex);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(m_ctx->Map(m_staging, 0, D3D11_MAP_READ, 0, &map))) return false;

        // The decoder reports damaged data here and nowhere else
        DXVA_Status_HEVC status[8]{};
        D3D11_VIDEO_DECODER_EXTENSION ext{};
        ext.Function              = 7;
        ext.pPrivateOutputData    = status;
        ext.PrivateOutputDataSize = sizeof(status);
        if (SUCCEEDED(m_vctx->DecoderExtension(m_dec, &ext)))
            for (const auto& s : status)
                if (s.StatusReportFeedbackNumber == m_report && s.bStatus > 1) ok = false;

        D3D11_TEXTURE2D_DESC td{};
        m_staging->GetDesc(&td);
        if (ok) use(static_cast<const uint8_t*>(map.pData), map.RowPitch, td.Height);
        m_ctx->Unmap(m_staging, 0);
        return ok;
    }
};

// Leaked on purpose: background threads may still decode while the process exits
Gpu& TheGpu() { static Gpu& g = *new Gpu(); return g; }

// ─── libheif plugin ──────────────────────────────────────────────────────────

struct Decoder
{
    Headers headers;
    std::vector<std::vector<uint8_t>> slices;
    std::vector<uint8_t> all;   // every NAL unit with its length, for grey pictures
    bool grey = false;
    bool refused = false;
    bool needUsualColour = false;
};

const heif_error kOk     = { heif_error_Ok, heif_suberror_Unspecified, "Success" };
const heif_error kRefuse = { heif_error_Decoder_plugin_error, heif_suberror_Unspecified, "Not decodable on the GPU" };

heif_error Push(void* raw, const void* data, size_t size, uintptr_t)
{
    auto& d = *static_cast<Decoder*>(raw);
    const auto* p = static_cast<const uint8_t*>(data);
    d.all.insert(d.all.end(), p, p + size);
    while (size >= 4 && !d.refused && !d.grey)
    {
        const size_t n = size_t(p[0]) << 24 | size_t(p[1]) << 16 | size_t(p[2]) << 8 | p[3];
        p += 4; size -= 4;
        if (n < 3 || n > size) { d.refused = true; break; }
        const int type = p[0] >> 1 & 63;
        if (type == 33)
        {
            // libheif sends the headers of the first tile twice
            d.headers = {};
            d.headers.haveSps = ParseSps(p, n, d.headers);
            d.grey    = d.headers.grey;
            d.refused = !d.grey && (!d.headers.haveSps || (d.needUsualColour && !d.headers.usualColour));
        }
        else if (type == 34) d.refused = !(d.headers.havePps = d.headers.haveSps && ParsePps(p, n, d.headers));
        else if (type == 19 || type == 20) d.slices.emplace_back(p, p + n);
        else if (type < 32)  d.refused = true;
        p += n; size -= n;
    }
    return d.refused ? kRefuse : kOk;
}

// Video decoders don't take grey-only pictures, which is how HEIC stores transparency
heif_error DecodeGrey(const std::vector<uint8_t>& nals, heif_image** out, const heif_security_limits* limits)
{
    de265_decoder_context* ctx = de265_new_decoder();
    for (size_t p = 0; p + 4 <= nals.size();)
    {
        const size_t n = size_t(nals[p]) << 24 | size_t(nals[p + 1]) << 16 | size_t(nals[p + 2]) << 8 | nals[p + 3];
        p += 4;
        if (n > nals.size() - p) break;
        de265_push_NAL(ctx, &nals[p], int(n), 0, nullptr);
        p += n;
    }
    de265_flush_data(ctx);
    const de265_image* pic = nullptr;
    for (int more = 1; more && !pic;)
    {
        if (de265_decode(ctx, &more) != DE265_OK) break;
        pic = de265_get_next_picture(ctx);
    }
    heif_image* img = nullptr;
    if (pic && de265_get_chroma_format(pic) == de265_chroma_mono && de265_get_bits_per_pixel(pic, 0) == 8)
    {
        const int w = de265_get_image_width(pic, 0), h = de265_get_image_height(pic, 0);
        int from = 0;
        const uint8_t* src = de265_get_image_plane(pic, 0, &from);
        if (heif_image_create(w, h, heif_colorspace_monochrome, heif_chroma_monochrome, &img).code) img = nullptr;
        if (img && heif_image_add_plane_safe(img, heif_channel_Y, w, h, 8, limits).code) { heif_image_release(img); img = nullptr; }
        if (img)
        {
            size_t to = 0;
            uint8_t* dst = heif_image_get_plane2(img, heif_channel_Y, &to);
            for (int r = 0; r < h; ++r) memcpy(dst + r * to, src + ptrdiff_t(r) * from, size_t(w));
        }
    }
    de265_free_decoder(ctx);
    *out = img;
    return img ? kOk : kRefuse;
}

heif_error DecodeNext(void* raw, heif_image** out, uintptr_t* userData, const heif_security_limits* limits)
{
    auto& d = *static_cast<Decoder*>(raw);
    *out = nullptr;
    if (userData) *userData = 0;
    if (d.grey) return d.all.empty() ? kRefuse : DecodeGrey(std::exchange(d.all, {}), out, limits);
    if (d.refused || !d.headers.haveSps || !d.headers.havePps || d.slices.empty()) return kRefuse;
    auto slices = std::move(d.slices);
    d.slices.clear();

    const Headers& h = d.headers;
    const uint32_t ctb = 8u << (h.pp.log2_min_luma_coding_block_size_minus3 + h.pp.log2_diff_max_min_luma_coding_block_size);
    if (h.pp.num_tile_columns_minus1 >= (h.width + ctb - 1) / ctb || h.pp.num_tile_rows_minus1 >= (h.height + ctb - 1) / ctb)
        return kRefuse;
    const int w = int(h.width - 2 * (h.cropL + h.cropR)), ht = int(h.height - 2 * (h.cropT + h.cropB));
    heif_image* img = nullptr;
    if (heif_image_create(w, ht, heif_colorspace_YCbCr, heif_chroma_420, &img).code) return kRefuse;
    if (heif_image_add_plane_safe(img, heif_channel_Y,  w, ht, 8, limits).code
        || heif_image_add_plane_safe(img, heif_channel_Cb, w / 2, ht / 2, 8, limits).code
        || heif_image_add_plane_safe(img, heif_channel_Cr, w / 2, ht / 2, 8, limits).code)
    {
        heif_image_release(img);
        return kRefuse;
    }
    size_t sy = 0, sb = 0, sr = 0;
    uint8_t* y  = heif_image_get_plane2(img, heif_channel_Y,  &sy);
    uint8_t* cb = heif_image_get_plane2(img, heif_channel_Cb, &sb);
    uint8_t* cr = heif_image_get_plane2(img, heif_channel_Cr, &sr);

    Gpu& gpu = TheGpu();
    std::lock_guard<std::mutex> lk(gpu.mutex);
    const bool ok = gpu.Decode(d.headers, slices, [&](const uint8_t* src, size_t pitch, UINT rows)
    {
        const uint8_t* luma = src + size_t(h.cropT) * 2 * pitch + size_t(h.cropL) * 2;
        for (int r = 0; r < ht; ++r) memcpy(y + r * sy, luma + r * pitch, size_t(w));
        const uint8_t* chroma = src + (size_t(rows) + h.cropT) * pitch + size_t(h.cropL) * 2;
        for (int r = 0; r < ht / 2; ++r)
        {
            const uint8_t* s = chroma + r * pitch;
            uint8_t *b = cb + r * sb, *c = cr + r * sr;
            for (int x = 0; x < w / 2; ++x) { b[x] = s[2 * x]; c[x] = s[2 * x + 1]; }
        }
    });
    if (!ok) { heif_image_release(img); return kRefuse; }

    // No colour profile here: libheif would convert the picture once more
    *out = img;
    return kOk;
}

heif_decoder_plugin MakePlugin(const char* id, bool needUsualColour)
{
    heif_decoder_plugin p = {
    5,
    []() -> const char* { return "Lumina D3D11 HEVC"; },
    nullptr,
    nullptr,
    // Below libde265's priority, so it is used only when asked for by name
    [](heif_compression_format f) { return f == heif_compression_HEVC ? 1 : 0; },
    [](void** d) { *d = new Decoder(); return kOk; },
    [](void* d) { delete static_cast<Decoder*>(d); },
    [](void* d, const void* data, size_t size) { return Push(d, data, size, 0); },
    [](void* d, heif_image** out) { return DecodeNext(d, out, nullptr, heif_get_global_security_limits()); },
    [](void*, int) {},
    id,
    [](void* d, heif_image** out, const heif_security_limits* l) { return DecodeNext(d, out, nullptr, l); },
    LIBHEIF_MAKE_VERSION(1, 21, 0),
    [](const heif_decoder_plugin_compressed_format_description* f) { return f->format == heif_compression_HEVC ? 1 : 0; },
    [](void** d, const heif_decoder_plugin_options*) { *d = new Decoder(); return kOk; },
    Push,
    [](void*) { return kOk; },
    DecodeNext,
    };
    if (needUsualColour)
    {
        p.new_decoder  = [](void** d) { *d = new Decoder(); static_cast<Decoder*>(*d)->needUsualColour = true; return kOk; };
        p.new_decoder2 = [](void** d, const heif_decoder_plugin_options*)
            { *d = new Decoder(); static_cast<Decoder*>(*d)->needUsualColour = true; return kOk; };
    }
    return p;
}

}  // namespace

static std::atomic<bool> g_enabled{false}, g_ready{false};

void GpuHevc::Enable()
{
    // libheif's plugin list has no lock: register before any thread decodes
    static const heif_decoder_plugin plain = MakePlugin(kDecoderId, false), strict = MakePlugin(kDecoderIdNoNclx, true);
    g_enabled = heif_register_decoder_plugin(&plain).code == heif_error_Ok
             && heif_register_decoder_plugin(&strict).code == heif_error_Ok;
}

bool GpuHevc::Active() { return g_ready; }

bool GpuHevc::Ready()
{
    if (!g_enabled) return false;
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            Gpu& gpu = TheGpu();
            std::lock_guard<std::mutex> lk(gpu.mutex);
            g_ready = gpu.Open();
        }).detach();
    });
    return g_ready;
}
