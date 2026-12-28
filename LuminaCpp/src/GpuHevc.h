#pragma once

namespace GpuHevc
{
    // For heif_decoding_options::decoder_id. Decoding fails for anything the graphics card can't do; retry without it.
    // The second one refuses pictures whose colour coding only the bitstream describes: for files without an nclx box.
    inline constexpr char kDecoderId[] = "lumina-d3d11", kDecoderIdNoNclx[] = "lumina-d3d11-no-nclx";

    void Enable();  // off by default: Explorer may unload LuminaShell.dll while the driver's threads run
    bool Ready();   // the first call starts opening the device in the background, which takes about 0.3 s
    bool Active();  // like Ready, but never starts anything
}
