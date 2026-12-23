#pragma once
#include <cstddef>
#include <cstdint>
enum { AVIF_FALSE = 0, AVIF_RESULT_OK = 0 };
struct avifRWData { uint8_t* data; size_t size; };
struct avifImage { avifRWData exif; };
struct avifDecoder { int ignoreExif; avifImage* image; };
inline avifDecoder* avifDecoderCreate() { return nullptr; }
inline int avifDecoderSetIOMemory(avifDecoder*, const uint8_t*, size_t) { return 1; }
inline int avifDecoderParse(avifDecoder*) { return 1; }
inline void avifDecoderDestroy(avifDecoder*) {}
