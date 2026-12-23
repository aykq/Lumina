#pragma once
#include <cstddef>
#include <cstdint>
struct WebPData { const uint8_t* bytes; size_t size; };
struct WebPChunkIterator { WebPData chunk; };
struct WebPDemuxer;
inline WebPDemuxer* WebPDemux(const WebPData*) { return nullptr; }
inline int WebPDemuxGetChunk(WebPDemuxer*, const char*, int, WebPChunkIterator*) { return 0; }
inline void WebPDemuxReleaseChunkIterator(WebPChunkIterator*) {}
inline void WebPDemuxDelete(WebPDemuxer*) {}
