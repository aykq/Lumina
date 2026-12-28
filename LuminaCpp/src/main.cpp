#include <windows.h>
#include <windowsx.h>   // GET_X_LPARAM, GET_Y_LPARAM
#include <shellapi.h>   // CommandLineToArgvW
#include <mmsystem.h>   // timeBeginPeriod / timeEndPeriod
#pragma comment(lib, "winmm.lib")
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <commdlg.h>
#pragma comment(lib, "comdlg32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#include <string>
#include <cmath>               // fabsf, expf, round
#include <thread>              // std::thread
#include <atomic>              // std::atomic
#include <vector>              // std::vector (DecodeResult piksel buffer'ı)
#include <deque>               // location prefetch queue
#include <unordered_map>       // Prefetch cache
#include <unordered_set>       // Prefetch desired set
#include <mutex>               // std::mutex
#include <condition_variable>  // location prefetch worker
#include <semaphore>           // std::counting_semaphore
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <cstdio>              // fopen, fwprintf (disk cache I/O)
#include "Renderer.h"
#include "FolderNavigator.h"
#include "ImageDecoder.h"
#include "GeoServices.h"
#include "GpuHevc.h"

// --- Sabitler ---

static constexpr UINT     WM_DECODE_DONE        = WM_APP + 1;
static constexpr UINT     WM_TILE_DONE          = WM_APP + 2;
static constexpr UINT     WM_THUMB_DONE         = WM_APP + 3;
static constexpr UINT     WM_META_DONE          = WM_APP + 4;  // hızlı metadata aşaması
static constexpr UINT     WM_LOCATION_DONE      = WM_APP + 5;  // Nominatim sonucu
static constexpr UINT     WM_PREVIEW_DONE       = WM_APP + 6;  // HEIC gömülü thumbnail
static constexpr UINT     WM_SAVE_DONE          = WM_APP + 7;  // arka plan kayıt tamamlandı
static constexpr UINT     WM_FILE_CHANGED       = WM_APP + 8;  // dizin değişikliği (watcher thread'den)
static constexpr UINT     WM_BATCH_PROGRESS     = WM_APP + 9;
static constexpr UINT_PTR kZoomIndicatorTimerID = 1;
static constexpr UINT_PTR kPanelAnimTimerID     = 2;
static constexpr UINT_PTR kAnimTimerID          = 3;
static constexpr UINT_PTR kZoomAnimTimerID      = 4;
static constexpr UINT_PTR kStripAnimTimerID     = 5;
static constexpr UINT_PTR kIndexIdleTimerID     = 6;  // 1.5s hareketsizlik → index fade başlar
static constexpr UINT_PTR kIndexFadeTimerID     = 7;  // index bar alpha animasyonu
static constexpr UINT_PTR kZoomFadeTimerID      = 8;  // zoom indicator alpha animasyonu
static constexpr UINT_PTR kCopyFeedbackTimerID  = 9;  // 1.5s kopyala feedback sıfırlama
static constexpr UINT_PTR kEditToolbarIdleTimerID = 10; // 2s hareketsizlik → edit toolbar fade başlar
static constexpr UINT_PTR kEditToolbarFadeTimerID = 11; // edit toolbar alpha animasyonu
static constexpr UINT_PTR kDirChangeTimerID       = 12; // dizin değişikliği debounce (200ms)
static constexpr UINT_PTR kTooltipDelayTimerID    = 13; // 500ms hover bekle → tooltip başlat
static constexpr UINT_PTR kTooltipFadeTimerID     = 14; // tooltip fade-in animasyonu
static constexpr UINT_PTR kDialogFadeTimerID      = 16; // modal dialog fade-in
static constexpr UINT_PTR kSaveBarFadeTimerID     = 17; // save bar fade-in
static constexpr UINT_PTR kEditMoreFadeTimerID    = 18; // araçlar paneli genişleme animasyonu
static constexpr UINT_PTR kToastTimerID           = 20;
static constexpr UINT_PTR kMapAttribTimerID       = 19; // harita "i" butonunda hover bekle → OSM atfını aç

// Animasyon timer aralığı — 7ms ≈ 143fps (timeBeginPeriod(1) ile hassas çalışır)
static constexpr UINT     kAnimIntervalMs       = 7;

// Panel ve zoom animasyon hızı — üstel sönüm sabiti (saniye⁻¹).
// lerp_per_frame = 1 - exp(-dt * speed); 60fps'de panel ≈ 0.33, zoom ≈ 0.25
static constexpr float    kPanelAnimSpeed       = 25.0f;
static constexpr float    kZoomAnimSpeed        = 30.0f;
static constexpr float    kStripAnimSpeed       = 25.0f;
static constexpr float    kDialogFadeSpeed      = 30.0f;  // ~150ms 0→1
static constexpr float    kSaveBarFadeSpeed     = 22.0f;  // ~210ms 0→1
static constexpr float    kEditMoreFadeSpeed    = 28.0f;  // ~160ms 0→1

// QPC frekansı ve son-tick zamanları — delta-time hesabı için
static LARGE_INTEGER      g_qpcFreq             = {};
static LARGE_INTEGER      g_panelAnimLastTime   = {};
static LARGE_INTEGER      g_zoomAnimLastTime    = {};
static LARGE_INTEGER      g_stripAnimLastTime   = {};
static double             g_animDueMs           = 0.0;
static LARGE_INTEGER      g_indexFadeLastTime   = {};
static LARGE_INTEGER      g_zoomFadeLastTime           = {};
static LARGE_INTEGER      g_editToolbarFadeLastTime    = {};
static LARGE_INTEGER      g_tooltipFadeLastTime        = {};
static LARGE_INTEGER      g_dialogFadeLastTime         = {};
static LARGE_INTEGER      g_saveBarFadeLastTime        = {};
static LARGE_INTEGER      g_editMoreFadeLastTime       = {};

// --- Arka plan decode ---

struct DecodeResult
{
    std::vector<uint8_t> pixels;
    UINT     width      = 0;
    UINT     height     = 0;
    std::wstring path;
    uint64_t generation = 0;
    ImageInfo info;   // decode thread'inde doldurulur
    // Animasyon frame'leri — boş = statik görüntü
    std::vector<AnimFrame> frames;
};

// Hızlı metadata aşaması sonucu — piksel içermez, sadece ImageInfo alanları
struct MetaResult
{
    ImageInfo    info;
    uint64_t     generation = 0;
};

// Nominatim reverse geocoding sonucu — piksel decode'dan bağımsız aşama
struct LocationResult
{
    std::wstring locationName;
    uint64_t     generation = 0;
};

// HEIC gömülü thumbnail sonucu — tam decode bitmeden anlık önizleme için
struct PreviewResult
{
    std::vector<uint8_t> pixels;   // BGRA pre-mul
    UINT     width      = 0;
    UINT     height     = 0;
    uint64_t generation = 0;
    std::wstring path;
};

// Düzenleme durumu — decode sonucunun düzenlenebilir kopyası (UI thread'e özel)
struct EditState
{
    std::vector<uint8_t> pixels;    // BGRA pre-multiplied, güncel düzenlenmiş piksel
    UINT         width    = 0;
    UINT         height   = 0;
    bool         isDirty  = false;  // kaydedilmemiş değişiklik var
    std::wstring filePath;          // kayıt hedefi
    std::wstring format;            // "JPEG", "PNG" vb.
};
static EditState g_edit;
static std::atomic<bool> g_isSaving{false};  // arka plan kayıt devam ediyor mu
static bool g_closeAfterSave = false;
static bool g_savingEdit = false;                // Save or Save As, not a converted copy
static std::function<void()> g_leave;            // waits for the unsaved changes dialog
static std::function<void()> g_leaveAfterSave;

struct BatchTotals
{
    int     saved = 0, existing = 0, conflicts = 0, failed = 0;
    bool    stopped = false;
    int64_t bytesBefore = 0, bytesAfter = 0;
};
static std::atomic<bool> g_batchRunning{false};  // g_isSaving is set as well
static std::atomic<bool> g_batchCancel{false};

struct SaveDoneResult
{
    bool         isBatch   = false;
    BatchTotals  batch;
    bool         success   = false;
    bool         isSaveAs  = false;
    bool         isRepack  = false;  // lossless JPEG <-> JXL
    bool         isConvert = false;  // must never retarget g_edit or clear the dirty state
    std::wstring savedPath;    // kaydedilen yol
    std::wstring format;       // kullanılan format
    std::wstring origPath;     // SaveAs öncesi orijinal yol (cache eviction için)
    uint64_t     generation = 0;  // photo on screen when the save started
    std::vector<uint8_t> pixels;  // what was written
    UINT         width     = 0;
    UINT         height    = 0;
};

static std::atomic<uint64_t> g_decodeGeneration{0};
static std::thread            g_decodeThread;

// Konum onay durumu — UI thread'de g_viewState.locationConsent ile eş zamanlı tutulur.
// Worker thread'lerin güvenli okuyabilmesi için atomic.
static std::atomic<int>       g_locationConsentAtomic{0};  // 0=NotAsked, 1=Enabled, 2=Disabled

// --- Prefetch cache ---

static std::mutex                                       g_cacheMutex;
static std::unordered_map<std::wstring, DecodeResult*> g_decodeCache;
static uint64_t                                        g_cacheEpoch = 0;  // a prefetch started before a save may hold the old pixels
static constexpr size_t                                kCacheMaxSize   = 8;   // ~390MB (12MP × 8)
static constexpr size_t                                kCacheMaxBytes  = 1ull << 30;  // animations can be far larger than a photo
static constexpr int                                   kPrefetchRange  = 2;

// --- GPS adres (Photon reverse geocoding) in-process + disk cache ---
// Key: ~50m hassasiyetle yuvarlanmış "%.4f,%.4f", Value: konum adı

static std::mutex                                       g_locationCacheMutex;
static std::unordered_map<std::wstring, std::wstring>  g_locationCache;

// --- GPS location prefetch queue ---
// Tek worker thread sıralı HTTP istekleri atar; Photon rate limit gerektirmez.
static std::deque<std::pair<double,double>>  g_locationPrefetchQueue;
static std::mutex                            g_locationPrefetchMutex;
static std::condition_variable               g_locationPrefetchCV;
static std::atomic<bool>                     g_locationPrefetchStop{false};
static std::thread                           g_locationPrefetchThread;
static constexpr size_t                      kLocationQueueMaxSize = 24;

// --- Metadata in-process cache ---
// Key: dosya yolu, Value: ImageInfo (EXIF + boyut alanları, piksel yok)
// EXIF parse tekrarını önler; g_locationCache ile aynı yaşam süresi.
static std::mutex                                       g_metaCacheMutex;
static std::unordered_map<std::wstring, ImageInfo>      g_metaCache;
static constexpr size_t                                 kMetaCacheMaxSize = 256;

// --- Background decode queue ---
enum class BgKind { Full, Thumb, HeicThumb };
struct BgJob { BgKind kind; std::wstring path; };

struct BgQueue
{
    std::mutex                               mutex;
    std::condition_variable                  cv;
    std::deque<BgJob>                        jobs;
    std::unordered_set<std::wstring>         desired;
    std::unordered_set<std::wstring>         thumbsRunning;
    std::chrono::steady_clock::time_point    heavyAfter{};   // Full HEIC jobs
    std::chrono::steady_clock::time_point    thumbsAfter{};  // HeicThumb jobs
    bool                                     thumbsFirst = true;
    bool                                     stop = false;
};
// Leaked on purpose: the detached worker may still touch it while the process exits.
static BgQueue& g_bg = *new BgQueue();

static constexpr auto kHeavyOpenDelay = std::chrono::milliseconds(700);
static constexpr auto kHeavyMinGap    = std::chrono::milliseconds(300);

// Superseded decodes give up while waiting here, so a held arrow key can't pile up full decodes.
static std::counting_semaphore<2> g_mainDecodeSlots{2};

static void LowerWorkerPriority()
{
    // Not THREAD_MODE_BACKGROUND_BEGIN: it also drops I/O priority, and thumbnails stall while the disk is busy.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    THREAD_POWER_THROTTLING_STATE eco{};
    eco.Version     = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    eco.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    eco.StateMask   = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &eco, sizeof(eco));
}

// --- Dizin değişiklik izleyici ---
static HANDLE       g_watchStopEvent = nullptr;  // manuel-reset event; set edilince thread durur
static std::thread  g_watchThread;
static std::wstring g_watchDirPath;

// --- Tile fetch cancel ---
static std::atomic<uint64_t>                           g_tileCancel{0};

// --- İleriye bildirimler ---
static void EnqueueLocationPrefetch(double lat, double lon);
static void PostThumbFromPixels(HWND hwnd, const DecodeResult& result);

// --- Decode yardımcıları ---

// Ortak decode mantığı — hem ana decode hem prefetch tarafından kullanılır.
// Cache'li FetchLocationName: aynı koordinat için tek HTTP isteği yapılır.
// Thread-safe: birden fazla thread aynı anda çağırabilir.
// ~50m hassasiyet: en yakın 0.0005 dereceye yuvarla, "%.4f,%.4f" formatında key üret.
static void MakeLocationKey(double lat, double lon, wchar_t* key, int keySize)
{
    double rLat = round(lat * 2000.0) / 2000.0;
    double rLon = round(lon * 2000.0) / 2000.0;
    swprintf_s(key, keySize, L"%.4f,%.4f", rLat, rLon);
}

static std::wstring FetchLocationCached(double lat, double lon)
{
    wchar_t key[32];
    MakeLocationKey(lat, lon, key, 32);

    {
        std::lock_guard<std::mutex> lk(g_locationCacheMutex);
        auto it = g_locationCache.find(key);
        if (it != g_locationCache.end())
            return it->second;
    }

    std::wstring name = FetchLocationName(lat, lon);

    {
        std::lock_guard<std::mutex> lk(g_locationCacheMutex);
        g_locationCache[key] = name;  // boş string de cache'lenir (başarısız istek tekrar atılmaz)
    }
    return name;
}

static void CacheMetaInfo(const std::wstring& path, const ImageInfo& info)
{
    std::lock_guard<std::mutex> lk(g_metaCacheMutex);
    if (g_metaCache.size() >= kMetaCacheMaxSize)
        g_metaCache.erase(g_metaCache.begin());
    g_metaCache[path] = info;
}

// g_locationCache'den anlık lookup — HTTP isteği yapmaz, sadece bellekten okur.
static std::wstring LookupLocationFromCache(double lat, double lon)
{
    wchar_t key[32];
    MakeLocationKey(lat, lon, key, 32);
    std::lock_guard<std::mutex> lk(g_locationCacheMutex);
    auto it = g_locationCache.find(key);
    return (it != g_locationCache.end()) ? it->second : std::wstring{};
}

// COM zaten başlatılmış olmalı. result->path önceden doldurulmuş olmalı.
// fetchLocation=false → Nominatim atlanır (StartDecode'da ayrı aşamada yapılır).
static void DoDecodeToResult(DecodeResult* result, bool fetchLocation = true, int maxThreads = 0)
{
    const std::wstring& path = result->path;

    // Dosya adı
    auto sep = path.rfind(L'\\');
    if (sep == std::wstring::npos) sep = path.rfind(L'/');
    result->info.filename = (sep != std::wstring::npos) ? path.substr(sep + 1) : path;

    // Dosya boyutu
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        result->info.fileSizeBytes =
            (static_cast<int64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    // Decode (tüm format desteği ImageDecoder'da)
    DecodeOutput decoded;
    bool decodeOk   = DecodeImage(path, decoded, maxThreads);
    bool hasContent = decodeOk && (!decoded.pixels.empty() || !decoded.frames.empty());

    if (hasContent)
    {
        result->pixels            = std::move(decoded.pixels);
        result->frames            = std::move(decoded.frames);
        result->width             = decoded.width;
        result->height            = decoded.height;
        result->info.width        = static_cast<int>(decoded.width);
        result->info.height       = static_cast<int>(decoded.height);
        result->info.format       = decoded.format;
        result->info.dateTaken    = decoded.dateTaken;
        result->info.cameraMake   = decoded.cameraMake;
        result->info.cameraModel  = decoded.cameraModel;
        result->info.aperture     = decoded.aperture;
        result->info.shutterSpeed = decoded.shutterSpeed;
        result->info.iso          = decoded.iso;
        result->info.gpsLatitude     = decoded.gpsLatitude;
        result->info.gpsLongitude    = decoded.gpsLongitude;
        result->info.gpsAltitude     = decoded.gpsAltitude;
        result->info.hasGpsDecimal   = decoded.hasGpsDecimal;
        result->info.gpsLatDecimal   = decoded.gpsLatDecimal;
        result->info.gpsLonDecimal   = decoded.gpsLonDecimal;
        result->info.iccProfileName  = decoded.iccProfileName;

        // Nominatim reverse geocoding — fetchLocation=false ise atlanır
        if (fetchLocation && decoded.hasGpsDecimal)
            result->info.gpsLocationName =
                FetchLocationCached(decoded.gpsLatDecimal, decoded.gpsLonDecimal);
    }
    else
    {
        result->info.errorMessage = L"Cannot open this file";
    }
}

static void StartDecode(HWND hwnd, const std::wstring& path)
{
    uint64_t gen = ++g_decodeGeneration;

    if (g_decodeThread.joinable())
        g_decodeThread.detach();

    g_decodeThread = std::thread([hwnd, path, gen]()
    {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        // ── Aşama 1: Hızlı metadata (piksel decode YOK) ──────────────────────
        // Önce meta cache'e bak; miss ise diskten oku ve cache'e yaz.
        {
            ImageInfo cachedMeta;
            bool metaHit = false;
            {
                std::lock_guard<std::mutex> lk(g_metaCacheMutex);
                auto it = g_metaCache.find(path);
                if (it != g_metaCache.end())
                {
                    cachedMeta = it->second;
                    metaHit    = true;
                }
            }

            if (metaHit)
            {
                // g_locationCache'de konum adı varsa hemen ekle (HTTP yapmaz)
                if (cachedMeta.hasGpsDecimal && cachedMeta.gpsLocationName.empty())
                    cachedMeta.gpsLocationName =
                        LookupLocationFromCache(cachedMeta.gpsLatDecimal, cachedMeta.gpsLonDecimal);

                if (g_decodeGeneration.load() == gen)
                {
                    auto* meta       = new MetaResult();
                    meta->generation = gen;
                    meta->info       = cachedMeta;
                    PostMessage(hwnd, WM_META_DONE, 0, reinterpret_cast<LPARAM>(meta));
                }
            }
            else
            {
                DecodeOutput metaOut;
                if (ExtractImageMeta(path, metaOut))
                {
                    ImageInfo mi;
                    mi.width          = static_cast<int>(metaOut.width);
                    mi.height         = static_cast<int>(metaOut.height);
                    mi.format         = metaOut.format;
                    mi.dateTaken      = metaOut.dateTaken;
                    mi.cameraMake     = metaOut.cameraMake;
                    mi.cameraModel    = metaOut.cameraModel;
                    mi.aperture       = metaOut.aperture;
                    mi.shutterSpeed   = metaOut.shutterSpeed;
                    mi.iso            = metaOut.iso;
                    mi.gpsLatitude    = metaOut.gpsLatitude;
                    mi.gpsLongitude   = metaOut.gpsLongitude;
                    mi.gpsAltitude    = metaOut.gpsAltitude;
                    mi.hasGpsDecimal  = metaOut.hasGpsDecimal;
                    mi.gpsLatDecimal  = metaOut.gpsLatDecimal;
                    mi.gpsLonDecimal  = metaOut.gpsLonDecimal;
                    mi.iccProfileName = metaOut.iccProfileName;
                    CacheMetaInfo(path, mi);

                    // g_locationCache'de konum adı varsa hemen ekle (HTTP yapmaz)
                    if (mi.hasGpsDecimal)
                        mi.gpsLocationName =
                            LookupLocationFromCache(mi.gpsLatDecimal, mi.gpsLonDecimal);

                    if (g_decodeGeneration.load() == gen)
                    {
                        auto* meta       = new MetaResult();
                        meta->generation = gen;
                        meta->info       = std::move(mi);
                        PostMessage(hwnd, WM_META_DONE, 0, reinterpret_cast<LPARAM>(meta));
                    }
                }
            }
        }

        bool heicWithoutPreview = false;
        // ── Aşama 1b: HEIC gömülü thumbnail (~5-20ms, cache miss fallback) ────────
        {
            auto dot2 = path.rfind(L'.');
            if (dot2 != std::wstring::npos)
            {
                std::wstring ext2 = path.substr(dot2 + 1);
                for (auto& c : ext2) c = towupper(c);
                if ((ext2 == L"HEIC" || ext2 == L"HEIF")
                    && g_decodeGeneration.load() == gen)
                {
                    auto* prev = new PreviewResult{};
                    prev->generation = gen;
                    prev->path       = path;
                    if (ExtractHEICEmbeddedPreview(path,
                            prev->pixels, prev->width, prev->height))
                    {
                        PostMessage(hwnd, WM_PREVIEW_DONE, 0,
                                    reinterpret_cast<LPARAM>(prev));
                    }
                    else
                    {
                        delete prev;
                        heicWithoutPreview = true;
                    }
                }
            }
        }

        // ── Aşama 2: Piksel decode (Nominatim YOK — görsel hemen görünsün) ─────
        auto* result       = new DecodeResult();
        result->path       = path;
        result->generation = gen;

        g_mainDecodeSlots.acquire();
        if (g_decodeGeneration.load() != gen)
        {
            g_mainDecodeSlots.release();
            delete result;
            CoUninitialize();
            return;
        }
        DoDecodeToResult(result, /*fetchLocation=*/false);
        g_mainDecodeSlots.release();

        // Must be posted before WM_DECODE_DONE, which queues every thumbnail still missing.
        if (heicWithoutPreview) PostThumbFromPixels(hwnd, *result);

        // GPS koordinatlarını Aşama 3 için kopyala (result UI thread'ine devrediliyor)
        const bool   hasGps = result->info.hasGpsDecimal;
        const double gpsLat = result->info.gpsLatDecimal;
        const double gpsLon = result->info.gpsLonDecimal;

        CoUninitialize();
        if (!PostMessage(hwnd, WM_DECODE_DONE, 0, reinterpret_cast<LPARAM>(result)))
            delete result;  // pencere yok olduysa sahiplik buraya düşer
        result = nullptr;

        // ── Aşama 3: Nominatim reverse geocoding (görsel zaten göründü) ─────────
        if (hasGps && g_locationConsentAtomic.load() == 1 && g_decodeGeneration.load() == gen)
        {
            auto locName = FetchLocationCached(gpsLat, gpsLon);
            if (!locName.empty() && g_decodeGeneration.load() == gen)
            {
                auto* loc           = new LocationResult{};
                loc->locationName   = std::move(locName);
                loc->generation     = gen;
                PostMessage(hwnd, WM_LOCATION_DONE, 0, reinterpret_cast<LPARAM>(loc));
            }
        }
    });
}

static void ForgetFile(const std::wstring& path)
{
    auto same = [&](const auto& e) { return _wcsicmp(e.first.c_str(), path.c_str()) == 0; };
    {
        std::lock_guard<std::mutex> lk(g_metaCacheMutex);
        std::erase_if(g_metaCache, same);
    }
    std::lock_guard<std::mutex> lk(g_cacheMutex);
    ++g_cacheEpoch;
    std::erase_if(g_decodeCache, [&](const auto& e)
    {
        if (!same(e)) return false;
        delete e.second;
        return true;
    });
}

static size_t DecodedBytes(const DecodeResult& r)
{
    size_t n = r.pixels.size();
    for (const auto& f : r.frames) n += f.pixels.size();
    return n;
}

static void CacheDecodeResult(DecodeResult* result, uint64_t epoch)
{
    std::unordered_set<std::wstring> desired;
    {
        std::lock_guard<std::mutex> lk(g_bg.mutex);
        desired = g_bg.desired;
    }
    std::vector<DecodeResult*> evicted;
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        if (g_decodeCache.count(result->path) || epoch != g_cacheEpoch)
            evicted.push_back(result);
        else
        {
            size_t bytes = DecodedBytes(*result);
            for (const auto& e : g_decodeCache) bytes += DecodedBytes(*e.second);
            while (!g_decodeCache.empty() && (g_decodeCache.size() >= kCacheMaxSize || bytes > kCacheMaxBytes))
            {
                auto it = std::find_if(g_decodeCache.begin(), g_decodeCache.end(),
                    [&](const auto& e) { return !desired.count(e.first); });
                if (it == g_decodeCache.end()) it = g_decodeCache.begin();
                bytes -= DecodedBytes(*it->second);
                evicted.push_back(it->second);
                g_decodeCache.erase(it);
            }
            g_decodeCache[result->path] = result;
        }
    }
    for (auto* e : evicted) delete e;
}

// --- Yardımcılar ---

// Decode sonucunu renderer'a uygular — UI thread'de çağrılmalıdır.
// result'ın sahipliğini almaz; çağıran silmekten sorumludur.
static void ApplyDecodeResult(HWND hwnd, DecodeResult* result);  // ileriye bildirim

static constexpr UINT kToastHoldMs = 2200;
static bool IsModalOpen();
static bool RefuseWhileSaving(HWND hwnd);
static void ShowToast(HWND hwnd, std::wstring text, UINT holdMs, bool done = false);
static void OpenDropped(HWND hwnd, const std::vector<std::wstring>& paths);

static void UpdateWindowTitle(HWND hwnd, const std::wstring& filePath)
{
    std::wstring title = L"Lumina";
    if (!filePath.empty())
    {
        auto pos = filePath.find_last_of(L"\\/");
        std::wstring name = (pos != std::wstring::npos) ? filePath.substr(pos + 1) : filePath;
        title = name + L" \u2014 Lumina";
    }
    SetWindowTextW(hwnd, title.c_str());
}

// --- Global durum ---

static Renderer*        g_renderer  = nullptr;
static FolderNavigator* g_navigator = nullptr;
static ViewState        g_viewState;
static ImageInfo        g_imageInfo;

struct SavedWindowRect { int x, y, w, h; bool valid; };
static SavedWindowRect  g_savedWindowRect = {};


// Pan sürükleme durumu
static bool  g_dragging        = false;
static float g_dragStartX      = 0.0f;
static float g_dragStartY      = 0.0f;
static float g_panAtDragStartX = 0.0f;
static float g_panAtDragStartY = 0.0f;

// Ok tıklama/sürükleme ayrımı
static bool  g_mouseInArrowZone  = false;
static float g_mouseDownX        = 0.0f;
static float g_mouseDownY        = 0.0f;
static bool  g_clickIsLeft       = false;
static bool  g_clickIsInfoButton = false;
static bool  g_clickIsDeleteBtn  = false;
static bool  g_clickInPanel      = false;  // Panel alanı tıklaması — drag/zoom engellenir
static bool  g_clickInStrip      = false;  // Strip veya toggle tıklaması
static bool  g_mouseTracking     = false;  // TrackMouseEvent kaydı aktif mi
static bool  g_clickInToolbar            = false;  // Edit toolbar butonu tıklaması
static bool  g_clickInSaveBar            = false;  // Save bar butonu tıklaması
static bool  g_rotFreeDlgSliderDragging  = false;  // Serbest döndürme slider sürükleniyor
static bool  g_cropDragging             = false;   // Kırpma tutamaç sürükleniyor
static int   g_cropDragHandle           = 0;       // Hangi tutamaç: 0=yok,1-4=köşe,5-8=kenar,9=taşı
static float g_cropDragAnchorX         = 0.0f;    // Sürükleme başlangıç fare X (ekran)
static float g_cropDragAnchorY         = 0.0f;
static float g_cropDragSavedX0         = 0.0f;    // Sürükleme başlangıcındaki cropX0
static float g_cropDragSavedY0         = 0.0f;
static float g_cropDragSavedX1         = 0.0f;
static float g_cropDragSavedY1         = 0.0f;


// --- Yardımcı: arrow zone hit-test ---

enum class ArrowZone { None, Left, Right };

// Tıklanabilir bölge: yatayda ok zone genişliği, dikeyde tam yükseklik (panel alanı hariç)
// panelW: mevcut panel genişliği (animasyonlu olabilir)
static ArrowZone HitTestArrow(HWND hwnd, float x, float y, float panelW)
{
    (void)y;  // Tam yükseklik — y kısıtlaması yok
    RECT rc;
    GetClientRect(hwnd, &rc);
    float availW = static_cast<float>(rc.right) - panelW;
    if (x < ArrowLayout::ZoneW)                         return ArrowZone::Left;
    if (x >= availW - ArrowLayout::ZoneW && x < availW) return ArrowZone::Right;
    return ArrowZone::None;
}

// --- Yardımcı: info button hit-test ---

static bool HitTestInfoButton(HWND hwnd, float x, float y, float panelW)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    float x0 = rc.right - InfoButton::Margin - InfoButton::Size - panelW;
    float y0 = InfoButton::Margin;
    float x1 = rc.right - InfoButton::Margin - panelW;
    float y1 = InfoButton::Margin + InfoButton::Size;
    return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}



static constexpr wchar_t kRegKey[] = L"Software\\Lumina";

static std::wstring PortableDataDirectory(const std::wstring& exe)
{
    const auto pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    const auto dir = exe.substr(0, pos + 1);
    DWORD attr = GetFileAttributesW((dir + L"portable.flag").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return dir + L"data";
}

static std::wstring g_portableData;

class Settings
{
    HKEY key = nullptr;
    std::wstring ini;
public:
    explicit Settings(bool write)
    {
        if (!g_portableData.empty())
        {
            if (write) CreateDirectoryW(g_portableData.c_str(), nullptr);
            ini = g_portableData + L"\\settings.ini";
        }
        else if (write)
            RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
        else
            RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &key);
    }
    ~Settings() { if (key) RegCloseKey(key); }
    Settings(const Settings&) = delete;
    Settings& operator=(const Settings&) = delete;

    void Set(const wchar_t* name, int value)
    {
        if (!ini.empty())
            WritePrivateProfileStringW(L"Lumina", name, std::to_wstring(value).c_str(), ini.c_str());
        else if (key)
            RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    }

    bool Get(const wchar_t* name, int& value) const
    {
        if (!ini.empty())
        {
            wchar_t buf[32]{};
            DWORD n = GetPrivateProfileStringW(L"Lumina", name, L"", buf, _countof(buf), ini.c_str());
            if (!n || n >= _countof(buf) - 1) return false;
            wchar_t* end = nullptr;
            auto parsed = wcstoll(buf, &end, 10);
            if (*end || parsed < INT_MIN || parsed > INT_MAX) return false;
            value = static_cast<int>(parsed);
            return true;
        }
        DWORD size = sizeof(value), type = REG_DWORD;
        return key && RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size)
            == ERROR_SUCCESS && size == sizeof(value) && type == REG_DWORD;
    }
};

struct FullScreen
{
    bool            active    = false;
    bool            showStrip = false;
    bool            showPanel = false;
    WINDOWPLACEMENT placement = {};
};
static FullScreen g_fullScreen;

static void SaveSettings()
{
    Settings s(true);
    s.Set(L"ShowInfoPanel", g_fullScreen.active ? g_fullScreen.showPanel : g_viewState.showInfoPanel);
    s.Set(L"Use12HourTime", g_viewState.use12HourTime);
    s.Set(L"ShowThumbStrip", g_fullScreen.active ? g_fullScreen.showStrip : g_viewState.showThumbStrip);
    s.Set(L"LocationConsent", static_cast<int>(g_viewState.locationConsent));
}


static void SaveWindowPlacement(HWND hwnd)
{
    RECT rc;
    if (g_fullScreen.active)
        rc = g_fullScreen.placement.rcNormalPosition;
    else if (IsIconic(hwnd))
    {
        // Küçültülmüşse normal (restored) pozisyonu al
        WINDOWPLACEMENT wp = { sizeof(WINDOWPLACEMENT) };
        if (!GetWindowPlacement(hwnd, &wp)) return;
        rc = wp.rcNormalPosition;
    }
    else
    {
        GetWindowRect(hwnd, &rc);
    }

    int w = rc.right  - rc.left;
    int h = rc.bottom - rc.top;
    if (w < 100 || h < 100) return;  // Anormal değerleri kaydetme

    Settings s(true);
    s.Set(L"WindowX", rc.left);
    s.Set(L"WindowY", rc.top);
    s.Set(L"WindowW", w);
    s.Set(L"WindowH", h);
}

static void LoadSettings()
{
    // Sistem locale'ini varsayılan olarak kullan (LOCALE_ITIME: "0"=12h, "1"=24h)
    wchar_t localeBuf[4] = {};
    GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_ITIME, localeBuf, _countof(localeBuf));
    g_viewState.use12HourTime = (localeBuf[0] != L'1');

    Settings s(false);
    int val;
    if (s.Get(L"ShowInfoPanel", val)) g_viewState.showInfoPanel = val != 0;
    if (s.Get(L"Use12HourTime", val)) g_viewState.use12HourTime = val != 0;
    if (s.Get(L"ShowThumbStrip", val)) g_viewState.showThumbStrip = val != 0;
    if (s.Get(L"LocationConsent", val) && (val == 1 || val == 2))
        g_viewState.locationConsent = static_cast<LocationConsent>(val);

    int x, y, w, h;
    if (s.Get(L"WindowX", x) && s.Get(L"WindowY", y) &&
        s.Get(L"WindowW", w) && s.Get(L"WindowH", h) &&
        w >= 100 && h >= 100 && w <= 65535 && h <= 65535 &&
        x <= INT_MAX - w && y <= INT_MAX - h)
    {
        RECT rc = { x, y, x + w, y + h };
        if (MonitorFromRect(&rc, MONITOR_DEFAULTTONULL))
            g_savedWindowRect = { x, y, w, h, true };
    }
    // Başlangıçta animasyon yok — doğrudan hedeflere atla
    g_viewState.panelAnimWidth  = g_viewState.showInfoPanel  ? PanelLayout::Width  : 0.0f;
    g_viewState.stripAnimHeight = g_viewState.showThumbStrip ? StripLayout::OpenH  : 0.0f;
    // Atomic'i ViewState ile senkronize et
    g_locationConsentAtomic.store(static_cast<int>(g_viewState.locationConsent));
}

// --- Animasyon başlatıcıları ---

static void StartPanelAnim(HWND hwnd)
{
    QueryPerformanceCounter(&g_panelAnimLastTime);
    KillTimer(hwnd, kPanelAnimTimerID);
    SetTimer(hwnd, kPanelAnimTimerID, kAnimIntervalMs, nullptr);
}

static void StartZoomAnim(HWND hwnd)
{
    QueryPerformanceCounter(&g_zoomAnimLastTime);
    KillTimer(hwnd, kZoomAnimTimerID);
    SetTimer(hwnd, kZoomAnimTimerID, kAnimIntervalMs, nullptr);
}

static void StartStripAnim(HWND hwnd)
{
    QueryPerformanceCounter(&g_stripAnimLastTime);
    KillTimer(hwnd, kStripAnimTimerID);
    SetTimer(hwnd, kStripAnimTimerID, kAnimIntervalMs, nullptr);
}

// Kullanıcı aktivitesinde çağrılır: alpha'yı 1'e sıfırlar,
// fade timer'larını durdurur ve 5s idle timer'ı yeniden başlatır.
static void ResetIndexIdleTimer(HWND hwnd)
{
    g_viewState.indexBarAlpha = 1.0f;
    KillTimer(hwnd, kIndexFadeTimerID);
    KillTimer(hwnd, kIndexIdleTimerID);
    SetTimer(hwnd, kIndexIdleTimerID, 1500, nullptr);
}

// --- Decode sonucu uygulama + prefetch tetikleyici ---

static double NowMs()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / g_qpcFreq.QuadPart;
}

// SetTimer rounds up to ~15.6 ms ticks; restarting from "now" on every frame would add that up and slow playback.
static UINT AdvanceAnimation(double nowMs)
{
    if (nowMs - g_animDueMs > 1000.0) g_animDueMs = nowMs;
    do g_animDueMs += (std::max)(10, g_renderer->AdvanceFrame());
    while (g_animDueMs <= nowMs);
    return static_cast<UINT>(std::ceil(g_animDueMs - nowMs));
}

// Decode sonucunu renderer'a ve g_imageInfo'ya uygular (UI thread'de çağrılır).
static void ApplyDecodeResult(HWND hwnd, DecodeResult* result)
{
    KillTimer(hwnd, kAnimTimerID);
    if (g_renderer) g_renderer->ClearAnimation();

    if (g_renderer)
    {
        if (!result->frames.empty())
        {
            g_renderer->ClearImage();
            g_renderer->LoadAnimationFrames(result->frames);
            int firstDur = g_renderer->GetCurrentFrameDuration();
            g_animDueMs = NowMs() + firstDur;
            SetTimer(hwnd, kAnimTimerID, static_cast<UINT>(firstDur), nullptr);
        }
        else if (!result->pixels.empty())
        {
            g_renderer->LoadImageFromPixels(
                result->pixels.data(), result->width, result->height, result->path);
        }
        else
        {
            g_renderer->ClearImage();
        }
    }
    g_imageInfo = result->info;
    if (!result->path.empty())
        CacheMetaInfo(result->path, result->info);

    // Edit state güncelle — animasyonlu görüntüler düzenlenemez
    if (!result->frames.empty())
    {
        g_viewState.editIsAnimated = true;
        g_edit.pixels.clear();
        g_edit.width  = 0;
        g_edit.height = 0;
    }
    else if (!result->pixels.empty())
    {
        g_viewState.editIsAnimated = false;
        g_edit.pixels  = result->pixels;
        g_edit.width   = result->width;
        g_edit.height  = result->height;
    }
    else
    {
        g_viewState.editIsAnimated = false;
        g_edit.pixels.clear();
        g_edit.width  = 0;
        g_edit.height = 0;
    }
    g_edit.filePath = result->path;
    g_edit.format   = result->info.format;
    g_edit.isDirty  = false;
    g_viewState.editDirty = false;
    g_viewState.saveBarAlpha = 0.0f;

    ResetIndexIdleTimer(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static bool IsHeicPath(const std::wstring& path)
{
    const auto dot = path.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    const wchar_t* ext = path.c_str() + dot;
    return _wcsicmp(ext, L".heic") == 0 || _wcsicmp(ext, L".heif") == 0;
}

static void TriggerPrefetch()
{
    if (!g_navigator || g_navigator->empty()) return;

    static int  lastIndex = -1;
    static int  direction = 1;
    static bool browsing  = false;
    const int   index     = g_navigator->index();
    if (lastIndex >= 0 && index != lastIndex)
    {
        browsing  = true;
        direction = index > lastIndex ? 1 : -1;
    }
    lastIndex = index;

    std::vector<std::wstring> wanted;
    const int range = browsing ? kPrefetchRange : 1;
    for (int d = 1; d <= range; ++d)
        for (int sign : { direction, -direction })
        {
            const std::wstring& p = g_navigator->peek_at_linear(d * sign);
            if (!p.empty()) wanted.push_back(p);
        }

    std::vector<std::wstring> missing;
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        for (const auto& p : wanted)
            if (!g_decodeCache.count(p)) missing.push_back(p);
    }
    {
        std::lock_guard<std::mutex> lk(g_bg.mutex);
        g_bg.desired = { wanted.begin(), wanted.end() };
        std::erase_if(g_bg.jobs, [](const BgJob& j) { return j.kind == BgKind::Full; });
        for (auto it = missing.rbegin(); it != missing.rend(); ++it)
            g_bg.jobs.push_front({ BgKind::Full, *it });
        const auto now = std::chrono::steady_clock::now();
        g_bg.thumbsFirst = !browsing;
        g_bg.heavyAfter  = browsing ? now : now + kHeavyOpenDelay;
        g_bg.thumbsAfter = GpuHevc::Active() ? now : g_bg.heavyAfter;
    }
    g_bg.cv.notify_all();
}

// --- Thumbnail decode yardımcıları ---

struct ThumbResult
{
    std::wstring         path;
    std::vector<uint8_t> pixels;  // BGRA pre-mul, ölçeklenmiş
    UINT                 width  = 0;
    UINT                 height = 0;
};

static void PostThumb(HWND hwnd, ThumbResult* result)
{
    if (!PostMessage(hwnd, WM_THUMB_DONE, 0, reinterpret_cast<LPARAM>(result)))
        delete result;
}

static void PostThumbFromPixels(HWND hwnd, const DecodeResult& result)
{
    auto* thumb = new ThumbResult();
    thumb->path = result.path;
    if (ScaleToThumbnail(result.pixels, result.width, result.height,
                         static_cast<UINT>(StripLayout::ThumbH),
                         thumb->pixels, thumb->width, thumb->height))
        PostThumb(hwnd, thumb);
    else
        delete thumb;
}

static void RunFullJob(HWND hwnd, const std::wstring& path)
{
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        if (g_decodeCache.count(path)) return;
        epoch = g_cacheEpoch;
    }
    auto* result = new DecodeResult();
    result->path = path;
    DoDecodeToResult(result, /*fetchLocation=*/false, /*maxThreads=*/1);

    bool thumbPending = false;
    {
        std::lock_guard<std::mutex> lk(g_bg.mutex);
        if (g_bg.stop) return;   // process is exiting; other globals may already be gone
        if (!g_bg.desired.count(path)) { delete result; return; }
        thumbPending = std::erase_if(g_bg.jobs, [&](const BgJob& j)
            { return j.kind == BgKind::HeicThumb && j.path == path; }) > 0;
    }
    if (thumbPending) PostThumbFromPixels(hwnd, *result);

    const bool   hasGps = result->info.hasGpsDecimal;
    const double gpsLat = result->info.gpsLatDecimal;
    const double gpsLon = result->info.gpsLonDecimal;
    CacheDecodeResult(result, epoch);
    if (hasGps) EnqueueLocationPrefetch(gpsLat, gpsLon);
}

static void RunThumbJob(HWND hwnd, const BgJob& job)
{
    auto* thumb = new ThumbResult();
    thumb->path = job.path;
    const bool heic = IsHeicPath(job.path);
    if (DecodeImageForThumbnail(job.path, static_cast<UINT>(StripLayout::ThumbH),
                                thumb->pixels, thumb->width, thumb->height,
                                /*maxThreads=*/1, /*allowFullHeicDecode=*/job.kind == BgKind::HeicThumb)
        && !thumb->pixels.empty())
    {
        PostThumb(hwnd, thumb);
        return;
    }
    delete thumb;
    if (!heic || job.kind == BgKind::HeicThumb) return;

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        auto it = g_decodeCache.find(job.path);
        if (it != g_decodeCache.end())
        {
            PostThumbFromPixels(hwnd, *it->second);
            return;
        }
    }
    std::lock_guard<std::mutex> lk(g_bg.mutex);
    if (g_bg.stop) return;
    g_bg.jobs.push_back({ BgKind::HeicThumb, job.path });
    g_bg.cv.notify_all();
}

static bool g_bgStarted = false;

static void BackgroundWorker(HWND hwnd, bool thumbsOnly)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LowerWorkerPriority();
    auto wanted  = [&](const BgJob& j) { return !thumbsOnly || j.kind != BgKind::Full; };
    auto readyAt = [](const BgJob& j)
    {
        if (j.kind == BgKind::HeicThumb) return g_bg.thumbsAfter;
        return j.kind == BgKind::Full && IsHeicPath(j.path) ? g_bg.heavyAfter : std::chrono::steady_clock::time_point{};
    };
    for (;;)
    {
        BgJob job;
        {
            std::unique_lock<std::mutex> lk(g_bg.mutex);
            for (;;)
            {
                if (g_bg.stop) return;
                const auto now = std::chrono::steady_clock::now();
                auto it = g_bg.jobs.end();
                if (g_bg.thumbsFirst)
                    it = std::find_if(g_bg.jobs.begin(), g_bg.jobs.end(),
                        [](const BgJob& j) { return j.kind == BgKind::Thumb; });
                if (it == g_bg.jobs.end())
                    it = std::find_if(g_bg.jobs.begin(), g_bg.jobs.end(),
                        [&](const BgJob& j) { return wanted(j) && readyAt(j) <= now; });
                if (it != g_bg.jobs.end())
                {
                    job = std::move(*it);
                    g_bg.jobs.erase(it);
                    if (job.kind != BgKind::Full) g_bg.thumbsRunning.insert(job.path);
                    break;
                }
                auto next = (std::chrono::steady_clock::time_point::max)();
                for (const auto& j : g_bg.jobs) if (wanted(j)) next = (std::min)(next, readyAt(j));
                if (next == (std::chrono::steady_clock::time_point::max)()) g_bg.cv.wait(lk);
                else                                                     g_bg.cv.wait_until(lk, next);
            }
        }
        const auto start = std::chrono::steady_clock::now();
        if (job.kind == BgKind::Full) RunFullJob(hwnd, job.path);
        else                          RunThumbJob(hwnd, job);

        std::lock_guard<std::mutex> lk(g_bg.mutex);
        if (g_bg.stop) return;
        if (job.kind != BgKind::Full) g_bg.thumbsRunning.erase(job.path);
        else if (IsHeicPath(job.path))
        {
            // Windows' HEIC decoder uses its own normal-priority threads: only spacing jobs out limits the load.
            const auto end = std::chrono::steady_clock::now();
            g_bg.heavyAfter = end + (std::max)(end - start, std::chrono::steady_clock::duration(kHeavyMinGap));
        }
    }
}

static void StartBackgroundWorker(HWND hwnd)
{
    if (g_bgStarted) return;
    g_bgStarted = true;
    std::thread(BackgroundWorker, hwnd, false).detach();
    std::thread(BackgroundWorker, hwnd, true).detach();
}

// --- Tile fetch yardımcıları ---

struct TileFetchResult
{
    int                  zoom        = 0;
    int                  x           = 0;
    int                  y           = 0;
    std::vector<uint8_t> pixels;     // BGRA pre-mul — PNG decode background thread'de yapılır
    UINT                 width       = 0;
    UINT                 height      = 0;
    uint64_t             cancelToken = 0;
};

// 3×2 tile grid'i (zoom 14) için 6 paralel fetch thread başlatır.
// Her thread kendi token kontrolünü yapar; geçersizse veriyi atmaz.
static void StartTileFetches(HWND hwnd, double lat, double lon)
{
    ++g_tileCancel;
    const uint64_t token = g_tileCancel.load();

    constexpr int kZoom = 14;
    int cx, cy;
    LatLonToTileXY(lat, lon, kZoom, cx, cy);

    for (int row = 0; row < 2; ++row)
    {
        for (int col = 0; col < 3; ++col)
        {
            const int tx = cx - 1 + col;
            const int ty = cy - 1 + row;

            std::thread([hwnd, tx, ty, token]()
            {
                if (g_tileCancel.load() != token) return;

                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

                // PNG indir
                std::vector<uint8_t> png = FetchOsmTile(kZoom, tx, ty);

                // PNG'yi BGRA piksellerine decode et — UI thread yerine burada yapılır
                std::vector<uint8_t> pixels;
                UINT w = 0, h = 0;
                if (!png.empty())
                    DecodePngToPixels(png.data(), png.size(), pixels, w, h);

                CoUninitialize();

                if (g_tileCancel.load() != token || pixels.empty()) return;

                auto* result        = new TileFetchResult();
                result->zoom        = kZoom;
                result->x           = tx;
                result->y           = ty;
                result->pixels      = std::move(pixels);
                result->width       = w;
                result->height      = h;
                result->cancelToken = token;

                PostMessage(hwnd, WM_TILE_DONE, 0, reinterpret_cast<LPARAM>(result));
            }).detach();
        }
    }
}

// --- GPS location disk cache ---

static std::wstring GetLocationCachePath()
{
    if (!g_portableData.empty()) return g_portableData + L"\\location_cache.txt";
    wchar_t appdata[MAX_PATH];
    if (!GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) return {};
    return std::wstring(appdata) + L"\\Lumina\\location_cache.txt";
}

static void LoadLocationCache()
{
    auto path = GetLocationCachePath();
    if (path.empty()) return;
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"r,ccs=UTF-8");
    if (!f) return;
    constexpr size_t kMaxCacheEntries = 10000;
    size_t entryCount = 0;
    wchar_t line[512];
    while (entryCount < kMaxCacheEntries && fgetws(line, 512, f))
    {
        std::wstring l(line);
        while (!l.empty() && (l.back() == L'\n' || l.back() == L'\r')) l.pop_back();
        auto tab = l.find(L'\t');
        if (tab == std::wstring::npos || tab == 0) continue;
        std::wstring key = l.substr(0, tab);
        std::wstring val = l.substr(tab + 1);
        std::lock_guard<std::mutex> lk(g_locationCacheMutex);
        g_locationCache[key] = val;
        ++entryCount;
    }
    fclose(f);
}

static void SaveLocationCache()
{
    auto path = GetLocationCachePath();
    if (path.empty()) return;
    auto dir = path.substr(0, path.rfind(L'\\'));
    CreateDirectoryW(dir.c_str(), nullptr);
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"w,ccs=UTF-8");
    if (!f) return;
    std::lock_guard<std::mutex> lk(g_locationCacheMutex);
    for (const auto& [key, val] : g_locationCache)
        if (!key.empty() && !val.empty())
            fwprintf(f, L"%ls\t%ls\n", key.c_str(), val.c_str());
    fclose(f);
}

// --- GPS location prefetch worker ---

static void EnqueueLocationPrefetch(double lat, double lon)
{
    if (g_locationConsentAtomic.load() != 1) return;
    wchar_t key[32];
    MakeLocationKey(lat, lon, key, 32);
    {
        std::lock_guard<std::mutex> lk(g_locationCacheMutex);
        if (g_locationCache.count(key)) return;
    }
    double rLat = round(lat * 2000.0) / 2000.0;
    double rLon = round(lon * 2000.0) / 2000.0;
    {
        std::lock_guard<std::mutex> lk(g_locationPrefetchMutex);
        for (const auto& c : g_locationPrefetchQueue)
            if (c.first == rLat && c.second == rLon) return;
        if (g_locationPrefetchQueue.size() >= kLocationQueueMaxSize)
            g_locationPrefetchQueue.pop_front();
        g_locationPrefetchQueue.emplace_back(rLat, rLon);
    }
    g_locationPrefetchCV.notify_one();
}

static void StartLocationPrefetchThread()
{
    g_locationPrefetchStop = false;
    g_locationPrefetchThread = std::thread([]()
    {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        while (true)
        {
            std::pair<double,double> coord;
            {
                std::unique_lock<std::mutex> lk(g_locationPrefetchMutex);
                g_locationPrefetchCV.wait(lk, []
                {
                    return g_locationPrefetchStop.load() || !g_locationPrefetchQueue.empty();
                });
                if (g_locationPrefetchStop && g_locationPrefetchQueue.empty()) break;
                coord = g_locationPrefetchQueue.front();
                g_locationPrefetchQueue.pop_front();
            }
            FetchLocationCached(coord.first, coord.second);
        }
        CoUninitialize();
    });
}

static void StopLocationPrefetchThread()
{
    {
        std::lock_guard<std::mutex> lk(g_locationPrefetchMutex);
        g_locationPrefetchStop = true;
        g_locationPrefetchQueue.clear();
    }
    g_locationPrefetchCV.notify_all();
    if (g_locationPrefetchThread.joinable())
        g_locationPrefetchThread.join();
}

static void TriggerLocationPrefetch()
{
    if (!g_navigator || g_navigator->empty()) return;
    for (int d = 1; d <= kPrefetchRange; ++d)
    {
        for (int sign : {+1, -1})
        {
            const std::wstring p = g_navigator->peek_at_linear(d * sign);
            if (p.empty()) continue;
            double lat = 0.0, lon = 0.0;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(g_metaCacheMutex);
                auto it = g_metaCache.find(p);
                if (it != g_metaCache.end() && it->second.hasGpsDecimal)
                    { lat = it->second.gpsLatDecimal; lon = it->second.gpsLonDecimal; found = true; }
            }
            if (!found)
            {
                std::lock_guard<std::mutex> lk(g_cacheMutex);
                auto it = g_decodeCache.find(p);
                if (it != g_decodeCache.end() && it->second->info.hasGpsDecimal)
                    { lat = it->second->info.gpsLatDecimal; lon = it->second->info.gpsLonDecimal; found = true; }
            }
            if (found) EnqueueLocationPrefetch(lat, lon);
        }
    }
}

// --- Dizin değişiklik izleyici ---

static void StopDirectoryWatcher()
{
    if (g_watchStopEvent)
    {
        SetEvent(g_watchStopEvent);
        if (g_watchThread.joinable()) g_watchThread.join();
        CloseHandle(g_watchStopEvent);
        g_watchStopEvent = nullptr;
    }
    g_watchDirPath.clear();
}

static void StartDirectoryWatcher(HWND hwnd, const std::wstring& dir)
{
    if (dir == g_watchDirPath) return;  // Aynı dizin — yeniden başlatma

    StopDirectoryWatcher();
    g_watchDirPath   = dir;
    g_watchStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_watchStopEvent) return;

    HANDLE stopEv = g_watchStopEvent;
    g_watchThread = std::thread([hwnd, dir, stopEv]()
    {
        HANDLE hDir = CreateFileW(
            dir.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr
        );
        if (hDir == INVALID_HANDLE_VALUE) return;

        char     buf[4096];
        OVERLAPPED ov = {};
        HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEvent) { CloseHandle(hDir); return; }
        ov.hEvent = hEvent;

        static const wchar_t* kImageExts[] = {
            L".jpg", L".jpeg", L".png", L".bmp", L".gif",
            L".tiff", L".tif", L".ico", L".webp",
            L".heic", L".heif", L".jxl", L".avif"
        };

        while (true)
        {
            ResetEvent(hEvent);
            BOOL ok = ReadDirectoryChangesW(
                hDir, buf, sizeof(buf), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME,
                nullptr, &ov, nullptr
            );
            if (!ok && GetLastError() != ERROR_IO_PENDING)
                break;

            HANDLE handles[2] = { hEvent, stopEv };
            DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);

            if (wait != WAIT_OBJECT_0)
            {
                // Durdurma isteği veya hata — bekleyen I/O'yu iptal et
                CancelIo(hDir);
                WaitForSingleObject(hEvent, 2000);
                break;
            }

            DWORD bytesRet = 0;
            GetOverlappedResult(hDir, &ov, &bytesRet, FALSE);
            if (bytesRet == 0)
            {
                // Buffer taştı — değişiklik var ama detay yok; her koşulda bildir
                PostMessage(hwnd, WM_FILE_CHANGED, 0, 0);
                continue;
            }

            // Bildirim kayıtlarını tara — en az bir resim dosyası etkilendiyse bildir
            bool hasImageChange = false;
            const char* p = buf;
            while (!hasImageChange)
            {
                const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(p);
                std::wstring name(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
                auto dotPos = name.rfind(L'.');
                if (dotPos != std::wstring::npos)
                {
                    std::wstring ext = name.substr(dotPos);
                    for (auto& c : ext) c = towlower(c);
                    for (auto kExt : kImageExts)
                        if (ext == kExt) { hasImageChange = true; break; }
                }
                if (fni->NextEntryOffset == 0) break;
                p += fni->NextEntryOffset;
            }

            if (hasImageChange)
                PostMessage(hwnd, WM_FILE_CHANGED, 0, 0);
        }

        CloseHandle(hEvent);
        CloseHandle(hDir);
    });
}

// Pencere genişliğine göre strip yarı-slot sayısını hesaplar
static int ComputeStripHalfCount(HWND hwnd)
{
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    float winW = static_cast<float>(rc.right - rc.left);
    // Ortalama slot genişliği: ThumbH * 1.3 oran (yatay) + PadX ≈ 92px
    constexpr float kAvgSlotW = StripLayout::ThumbH * 1.3f + StripLayout::PadX;
    int half = static_cast<int>(winW / 2.0f / kAvgSlotW) + 1;
    return (half < StripLayout::HalfCount) ? StripLayout::HalfCount : half;
}

// Strip slot'larını navigator'a göre renderer'a yükler
static void UpdateStripSlots(HWND hwnd)
{
    if (!g_renderer) return;
    if (!g_navigator || g_navigator->empty())
    {
        g_renderer->SetStripSlots({}, 0);
        return;
    }
    int kHalf = ComputeStripHalfCount(hwnd);
    std::vector<std::wstring> paths;
    paths.reserve(2 * kHalf + 1);
    for (int i = -kHalf; i <= kHalf; ++i)
        paths.push_back(g_navigator->peek_at_linear(i));  // döngüsüz: sınır dışı = boş
    g_renderer->SetStripSlots(paths, kHalf);
}

static void TriggerThumbFetches(HWND hwnd)
{
    if (!g_renderer || !g_navigator || g_navigator->empty()) return;
    std::vector<std::wstring> missing;
    auto fetch = [&](int i)
    {
        const std::wstring& path = g_navigator->peek_at_linear(i);
        if (!path.empty() && !g_renderer->HasThumbnail(path)) missing.push_back(path);
    };
    const int kHalf = ComputeStripHalfCount(hwnd);
    fetch(0);
    for (int d = 1; d <= kHalf; ++d) { fetch(d); fetch(-d); }

    {
        std::lock_guard<std::mutex> lk(g_bg.mutex);
        std::erase_if(g_bg.jobs, [](const BgJob& j) { return j.kind != BgKind::Full; });
        for (auto& p : missing)
            if (!g_bg.thumbsRunning.count(p)) g_bg.jobs.push_back({ BgKind::Thumb, std::move(p) });
    }
    g_bg.cv.notify_all();
}

// --- Yardımcı: ViewState'in UI alanlarını koruyarak navigasyon ---

static void ResetViewState()
{
    bool            keepPanel    = g_viewState.showInfoPanel;
    float           keepAnimW    = g_viewState.panelAnimWidth;
    bool            keep12h      = g_viewState.use12HourTime;
    bool            keepStrip    = g_viewState.showThumbStrip;
    float           keepStripH   = g_viewState.stripAnimHeight;
    LocationConsent keepConsent  = g_viewState.locationConsent;
    bool            keepHidden   = g_viewState.controlsHidden;
    std::wstring    keepToast    = std::move(g_viewState.toastText);
    const float     keepAlpha    = g_viewState.toastAlpha, keepAge = g_viewState.toastAgeMs;
    const bool      keepDone     = g_viewState.toastDone;
    g_viewState = ViewState{};
    g_viewState.toastText       = std::move(keepToast);
    g_viewState.toastAlpha      = keepAlpha;
    g_viewState.toastAgeMs      = keepAge;
    g_viewState.toastDone       = keepDone;
    g_viewState.controlsHidden  = keepHidden;
    g_viewState.showInfoPanel   = keepPanel;
    g_viewState.panelAnimWidth  = keepAnimW;
    g_viewState.use12HourTime   = keep12h;
    g_viewState.showThumbStrip  = keepStrip;
    g_viewState.stripAnimHeight = keepStripH;
    g_viewState.locationConsent = keepConsent;
}

static constexpr wchar_t kEmptyHint[] = L"Drop a photo here or press Ctrl+O to open one\nF1 shows all shortcuts";

static void ShowNothing(HWND hwnd)
{
    ++g_decodeGeneration;
    if (g_renderer) { g_renderer->ClearAnimation(); g_renderer->ClearImage(); g_renderer->SetStripSlots({}, 0); }
    ResetViewState();
    g_imageInfo   = ImageInfo{};
    g_imageInfo.errorMessage = kEmptyHint;
    g_edit        = EditState{};
    UpdateWindowTitle(hwnd, L"");
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void NavigateTo(HWND hwnd, const std::wstring& path)
{
    KillTimer(hwnd, kAnimTimerID);
    KillTimer(hwnd, kZoomAnimTimerID);
    KillTimer(hwnd, kDialogFadeTimerID);
    KillTimer(hwnd, kSaveBarFadeTimerID);
    KillTimer(hwnd, kEditMoreFadeTimerID);
    if (g_renderer) g_renderer->ClearAnimation();
    UpdateWindowTitle(hwnd, path);
    { std::lock_guard<std::mutex> lk(g_bg.mutex); g_bg.jobs.clear(); }
    ++g_tileCancel;   // Eski tile fetch thread'lerini iptal et

    if (!g_edit.isDirty && !g_edit.pixels.empty() && g_edit.filePath != path
        && GetFileAttributesW(g_edit.filePath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        auto* left   = new DecodeResult();
        left->path   = g_edit.filePath;
        left->pixels = std::move(g_edit.pixels);
        left->width  = g_edit.width;
        left->height = g_edit.height;
        left->info   = g_imageInfo;
        CacheDecodeResult(left, g_cacheEpoch);  // only the UI thread changes the epoch
    }

    // Edit durumunu temizle — navigasyonda kaydedilmemiş değişiklikler atılır
    g_edit.isDirty             = false;
    g_edit.pixels.clear();
    g_edit.filePath.clear();   // empty until the new photo is on screen: nothing may act on the one being left
    g_viewState.editDirty      = false;
    g_viewState.editIsAnimated = false;
    g_viewState.editToolbarAlpha       = 0.0f;
    g_viewState.editToolbarHoverBtn    = 0;
    g_viewState.editToolbarTooltipAlpha = 0.0f;
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kTooltipDelayTimerID);
    KillTimer(hwnd, kTooltipFadeTimerID);
    KillTimer(hwnd, kMapAttribTimerID);

    ResetViewState();
    if (g_navigator)
    {
        g_viewState.imageIndex = g_navigator->index() + 1;
        g_viewState.imageTotal = g_navigator->total();
    }

    // Info panelini hemen güncelle: dosya adı + boyutu anında göster, EXIF temizle
    g_imageInfo = ImageInfo{};
    {
        auto sep = path.rfind(L'\\');
        if (sep == std::wstring::npos) sep = path.rfind(L'/');
        g_imageInfo.filename = (sep != std::wstring::npos) ? path.substr(sep + 1) : path;
    }
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
            g_imageInfo.fileSizeBytes =
                (static_cast<int64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }

    // Prefetch cache kontrolü — hit ise anında uygula
    {
        DecodeResult* cached = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            auto it = g_decodeCache.find(path);
            if (it != g_decodeCache.end())
            {
                cached = it->second;
                g_decodeCache.erase(it);
            }
        }  // lock burada serbest bırakılır

        if (cached)
        {
            // g_decodeGeneration'ı ilerlet — eski decode thread'i (varsa) geçersiz kılınır
            ++g_decodeGeneration;
            ApplyDecodeResult(hwnd, cached);
            delete cached;
            // Lock serbest bırakıldıktan sonra prefetch tetikle (deadlock önlemi)
            TriggerPrefetch();
            TriggerLocationPrefetch();
            UpdateStripSlots(hwnd);
            TriggerThumbFetches(hwnd);
            // GPS varsa OSM tile + konum adı çek — yalnızca kullanıcı onayı varsa
            if (g_imageInfo.hasGpsDecimal && g_viewState.locationConsent == LocationConsent::Enabled)
            {
                StartTileFetches(hwnd, g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                // Önce g_locationCache'den anlık lookup — HTTP gerektirmez
                if (g_imageInfo.gpsLocationName.empty())
                    g_imageInfo.gpsLocationName =
                        LookupLocationFromCache(g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                // Hâlâ boşsa (cache miss) arka planda Nominatim çek
                if (g_imageInfo.gpsLocationName.empty())
                {
                    const uint64_t gen = g_decodeGeneration.load();
                    const double   lat = g_imageInfo.gpsLatDecimal;
                    const double   lon = g_imageInfo.gpsLonDecimal;
                    std::thread([hwnd, lat, lon, gen]()
                    {
                        auto locName = FetchLocationCached(lat, lon);
                        if (!locName.empty() && g_decodeGeneration.load() == gen)
                        {
                            auto* loc         = new LocationResult{};
                            loc->locationName = std::move(locName);
                            loc->generation   = gen;
                            PostMessage(hwnd, WM_LOCATION_DONE, 0,
                                        reinterpret_cast<LPARAM>(loc));
                        }
                    }).detach();
                }
            }
            return;
        }
    }

    // Cache miss — normal decode başlat; strip slot'larını hemen güncelle
    ResetIndexIdleTimer(hwnd);
    UpdateStripSlots(hwnd);
    StartDecode(hwnd, path);
    // Filmstrip thumbnail varsa geçici önizleme olarak göster — tam decode gelince değişir.
    // HEIC istisnası kaldırıldı: gömülü thumbnail'i olmayan eski Lumina-düzenli HEIC'lerde
    // önizleme gösterilmezdi; ekranda 2 saniye önceki fotoğraf kalıyordu.
    if (g_renderer && g_renderer->HasThumbnail(path) && g_renderer->ShowThumbnailAsPlaceholder(path))
        g_edit.filePath = path;
    InvalidateRect(hwnd, nullptr, FALSE);
}

// --- Zoom yardımcısı ---

// Yeni zoom hedefini (target) hesaplar; animasyon timer smoothly yaklaşır.
// Temel olarak mevcut *animasyonlu* pozisyon (zoomFactor/panX/panY) kullanılır —
// böylece hızlı scroll'da her tick önceki animasyonun üstüne biner.
static void ApplyZoom(HWND hwnd, float cx, float cy, float newZoom)
{
    constexpr float kMinZoom  = 0.1f;
    constexpr float kMaxZoom  = 10.0f;
    constexpr float kSnapZoom = 1.0f;
    constexpr float kSnapTol  = 0.02f;

    newZoom = max(kMinZoom, min(kMaxZoom, newZoom));
    if (fabsf(newZoom - kSnapZoom) < kSnapTol) newZoom = kSnapZoom;

    RECT rc;
    GetClientRect(hwnd, &rc);
    float availW = (rc.right - rc.left) - g_viewState.panelAnimWidth;
    float halfW = availW * 0.5f;
    float halfH = ((rc.bottom - rc.top) - g_viewState.stripAnimHeight) * 0.5f;

    // Hedef pozisyonu temel al — hızlı scroll'da doğru birikim için
    float ratio = newZoom / g_viewState.zoomTarget;
    g_viewState.panXTarget = (cx - halfW) - (cx - halfW - g_viewState.panXTarget) * ratio;
    g_viewState.panYTarget = (cy - halfH) - (cy - halfH - g_viewState.panYTarget) * ratio;
    g_viewState.zoomTarget = newZoom;

    StartZoomAnim(hwnd);
}

static void ShowZoomIndicator(HWND hwnd)
{
    g_viewState.zoomIndicatorAlpha = 1.0f;
    KillTimer(hwnd, kZoomFadeTimerID);
    KillTimer(hwnd, kZoomIndicatorTimerID);
    SetTimer(hwnd, kZoomIndicatorTimerID, 1500, nullptr);
}

// --- Piksel döndürme ---

// 90° saat yönünde: new(nx,ny) = old(col=ny, row=H-1-nx); yeni W=eskiH, yeni H=eskiW
static void RotatePixels90CW(std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const UINT newW = height, newH = width;
    std::vector<uint8_t> dst(static_cast<size_t>(newW) * newH * 4);
    for (UINT ny = 0; ny < newH; ++ny)
        for (UINT nx = 0; nx < newW; ++nx)
        {
            const uint8_t* src = &pixels[((height - 1 - nx) * width + ny) * 4];
            uint8_t* d = &dst[(ny * newW + nx) * 4];
            d[0] = src[0]; d[1] = src[1]; d[2] = src[2]; d[3] = src[3];
        }
    pixels = std::move(dst);
    width  = newW;
    height = newH;
}

// 90° saat yönü tersine: new(nx,ny) = old(col=W-1-ny, row=nx); yeni W=eskiH, yeni H=eskiW
static void RotatePixels90CCW(std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const UINT newW = height, newH = width;
    std::vector<uint8_t> dst(static_cast<size_t>(newW) * newH * 4);
    for (UINT ny = 0; ny < newH; ++ny)
        for (UINT nx = 0; nx < newW; ++nx)
        {
            const uint8_t* src = &pixels[(nx * width + (width - 1 - ny)) * 4];
            uint8_t* d = &dst[(ny * newW + nx) * 4];
            d[0] = src[0]; d[1] = src[1]; d[2] = src[2]; d[3] = src[3];
        }
    pixels = std::move(dst);
    width  = newW;
    height = newH;
}

// Serbest açı döndürme (bilineer): ters haritalama ile kaynak piksel örneklenir.
// Çıkış boyutu girişle aynı; kapsam dışı pikseller siyah (0) bırakılır.
static void RotatePixelsFree(std::vector<uint8_t>& pixels, UINT width, UINT height, float angleDeg)
{
    if (fabsf(angleDeg) < 0.001f) return;

    const float rad  = -angleDeg * 3.14159265f / 180.0f;  // negatif: ters dönüşüm için
    const float cosA = cosf(rad);
    const float sinA = sinf(rad);
    const float cx   = (width  - 1) * 0.5f;
    const float cy   = (height - 1) * 0.5f;

    std::vector<uint8_t> dst(static_cast<size_t>(width) * height * 4, 0);

    for (UINT dy = 0; dy < height; ++dy)
    {
        const float fy = dy - cy;
        for (UINT dx = 0; dx < width; ++dx)
        {
            const float fx = dx - cx;
            // Ters döndürme: hedef pikselin kaynaktaki konumunu bul
            const float sx = cosA * fx - sinA * fy + cx;
            const float sy = sinA * fx + cosA * fy + cy;

            if (sx >= 0.0f && sx < static_cast<float>(width  - 1) &&
                sy >= 0.0f && sy < static_cast<float>(height - 1))
            {
                const int   x0 = static_cast<int>(sx);
                const int   y0 = static_cast<int>(sy);
                const float tx = sx - x0;
                const float ty = sy - y0;

                const uint8_t* p00 = &pixels[(static_cast<size_t>(y0)     * width + x0)     * 4];
                const uint8_t* p10 = &pixels[(static_cast<size_t>(y0)     * width + x0 + 1) * 4];
                const uint8_t* p01 = &pixels[(static_cast<size_t>(y0 + 1) * width + x0)     * 4];
                const uint8_t* p11 = &pixels[(static_cast<size_t>(y0 + 1) * width + x0 + 1) * 4];
                uint8_t* d = &dst[(static_cast<size_t>(dy) * width + dx) * 4];

                for (int c = 0; c < 4; ++c)
                {
                    float v = p00[c] * (1.0f - tx) * (1.0f - ty)
                            + p10[c] *          tx  * (1.0f - ty)
                            + p01[c] * (1.0f - tx) *          ty
                            + p11[c] *          tx  *          ty;
                    d[c] = static_cast<uint8_t>(v + 0.5f);
                }
            }
        }
    }

    pixels = std::move(dst);
    // Genişlik ve yükseklik değişmez
}

// --- Dosya yardımcıları ---

static std::wstring GetFormatFromPath(const std::wstring& path)
{
    auto dot = path.rfind(L'.');
    if (dot == std::wstring::npos) return L"JPEG";
    std::wstring ext = path.substr(dot + 1);
    for (auto& c : ext) c = towupper(c);
    if (ext == L"JPG" || ext == L"JPEG") return L"JPEG";
    if (ext == L"PNG")                   return L"PNG";
    if (ext == L"BMP")                   return L"BMP";
    if (ext == L"TIFF" || ext == L"TIF") return L"TIFF";
    if (ext == L"WEBP")                  return L"WebP";
    if (ext == L"HEIC" || ext == L"HEIF") return L"HEIC";
    if (ext == L"JXL")                   return L"JXL";
    if (ext == L"AVIF")                  return L"AVIF";
    return L"JPEG";
}

static std::wstring ShowSaveAsDialog(HWND hwnd, const std::wstring& currentPath)
{
    // Filter sırası — nFilterIndex (1 tabanlı) ile eşleşmeli
    static const wchar_t* kExts[] = {
        L"jpg", L"png", L"webp", L"bmp", L"tiff", L"heic", L"jxl", L"avif"
    };

    wchar_t buf[MAX_PATH] = {};
    if (!currentPath.empty())
        wcsncpy_s(buf, currentPath.c_str(), MAX_PATH - 1);

    // Mevcut dosyanın uzantısına göre başlangıç filter'ı seç
    DWORD initIdx = 1; // varsayılan: JPEG
    {
        auto dot = currentPath.rfind(L'.');
        if (dot != std::wstring::npos) {
            std::wstring ext = currentPath.substr(dot + 1);
            for (auto& c : ext) c = towupper(c);
            if      (ext == L"PNG")                     initIdx = 2;
            else if (ext == L"WEBP")                    initIdx = 3;
            else if (ext == L"BMP")                     initIdx = 4;
            else if (ext == L"TIFF" || ext == L"TIF")  initIdx = 5;
            else if (ext == L"HEIC" || ext == L"HEIF") initIdx = 6;
            else if (ext == L"JXL")                     initIdx = 7;
            else if (ext == L"AVIF")                    initIdx = 8;
        }
    }

    OPENFILENAMEW ofn = {};
    ofn.lStructSize   = sizeof(ofn);
    ofn.hwndOwner     = hwnd;
    ofn.lpstrFile     = buf;
    ofn.nMaxFile      = MAX_PATH;
    ofn.lpstrFilter   = L"JPEG\0*.jpg;*.jpeg\0PNG\0*.png\0WebP\0*.webp\0"
                        L"BMP\0*.bmp\0TIFF\0*.tiff;*.tif\0HEIC\0*.heic;*.heif\0"
                        L"JXL\0*.jxl\0AVIF\0*.avif\0\0";
    ofn.nFilterIndex  = initIdx;
    ofn.Flags         = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

    if (!GetSaveFileNameW(&ofn)) return L"";

    // Seçilen filter'a göre uzantıyı zorla — kullanıcı JPEG seçtiyse
    // dosya adı .heic kalsa bile .jpg uzantılı yola döndür.
    std::wstring result = buf;
    DWORD idx = ofn.nFilterIndex - 1; // 0 tabanlı
    if (idx < ARRAYSIZE(kExts)) {
        auto dot = result.rfind(L'.');
        auto sep = result.find_last_of(L"\\/");
        const bool hasExt = (dot != std::wstring::npos) && (sep == std::wstring::npos || dot > sep);
        std::wstring stem = hasExt ? result.substr(0, dot) : result;
        std::wstring corrected = stem + L'.' + kExts[idx];

        // Uzantı değiştiyse ve hedef dosya mevcutsa overwrite sor
        if (corrected != result &&
            GetFileAttributesW(corrected.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::wstring fname = corrected.substr(corrected.find_last_of(L"\\/") + 1);
            std::wstring msg   = fname + L" already exists.\nDo you want to overwrite it?";
            if (MessageBoxW(hwnd, msg.c_str(), L"Confirm Overwrite",
                            MB_YESNO | MB_ICONWARNING) != IDYES)
                return L"";
        }
        result = corrected;
    }
    return result;
}

// --- Edit eylem yardımcıları ---

// Ortak: düzenlenmiş piksel buffer'ını renderer'a yükler, zoom/pan sıfırlar
static void DoApplyEdit(HWND hwnd)
{
    if (g_renderer)
        g_renderer->LoadImageFromPixels(
            g_edit.pixels.data(), g_edit.width, g_edit.height, g_edit.filePath);
    g_viewState.zoomFactor = g_viewState.zoomTarget = 1.0f;
    g_viewState.panX = g_viewState.panXTarget = 0.0f;
    g_viewState.panY = g_viewState.panYTarget = 0.0f;
    KillTimer(hwnd, kZoomAnimTimerID);
}

static void DoRotateCW(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;
    RotatePixels90CW(g_edit.pixels, g_edit.width, g_edit.height);
    g_edit.isDirty         = true;
    if (!g_viewState.editDirty) { g_viewState.saveBarAlpha = 0.0f; QueryPerformanceCounter(&g_saveBarFadeLastTime); KillTimer(hwnd, kSaveBarFadeTimerID); SetTimer(hwnd, kSaveBarFadeTimerID, kAnimIntervalMs, nullptr); }
    g_viewState.editDirty  = true;
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    DoApplyEdit(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void DoRotateCCW(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;
    RotatePixels90CCW(g_edit.pixels, g_edit.width, g_edit.height);
    g_edit.isDirty         = true;
    if (!g_viewState.editDirty) { g_viewState.saveBarAlpha = 0.0f; QueryPerformanceCounter(&g_saveBarFadeLastTime); KillTimer(hwnd, kSaveBarFadeTimerID); SetTimer(hwnd, kSaveBarFadeTimerID, kAnimIntervalMs, nullptr); }
    g_viewState.editDirty  = true;
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    DoApplyEdit(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Piksel tamponunu merkezden kırp — boyut küçülür, orijinal buffer'ın orta bölgesi alınır.
static void CropPixelsCenter(std::vector<uint8_t>& pixels, UINT& width, UINT& height,
                              UINT newW, UINT newH)
{
    if (newW == 0 || newH == 0 || (newW == width && newH == height)) return;
    const UINT x0 = (width  - newW) / 2;
    const UINT y0 = (height - newH) / 2;
    std::vector<uint8_t> dst(static_cast<size_t>(newW) * newH * 4);
    for (UINT y = 0; y < newH; ++y)
    {
        const uint8_t* src = &pixels[((y0 + y) * width + x0) * 4];
        uint8_t*       d   = &dst[y * newW * 4];
        memcpy(d, src, static_cast<size_t>(newW) * 4);
    }
    pixels = std::move(dst);
    width  = newW;
    height = newH;
}

// Piksel tamponunu keyfi dikdörtgenden kırp (piksel koordinatları)
static void CropPixelsRect(std::vector<uint8_t>& pixels, UINT& width, UINT& height,
                            UINT x0, UINT y0, UINT x1, UINT y1)
{
    x0 = min(x0, width);  x1 = min(x1, width);
    y0 = min(y0, height); y1 = min(y1, height);
    if (x0 >= x1 || y0 >= y1) return;
    UINT newW = x1 - x0, newH = y1 - y0;
    if (newW == width && newH == height && x0 == 0 && y0 == 0) return;
    std::vector<uint8_t> dst(static_cast<size_t>(newW) * newH * 4);
    for (UINT y = 0; y < newH; ++y)
    {
        const uint8_t* src = &pixels[((y0 + y) * width + x0) * 4];
        uint8_t*       d   = &dst[y * newW * 4];
        memcpy(d, src, static_cast<size_t>(newW) * 4);
    }
    pixels = std::move(dst);
    width  = newW;
    height = newH;
}

// Görüntü ekran rect'ini hesapla (kırpma koordinat dönüşümü için)
static D2D1_RECT_F ComputeImageDisplayRect(HWND hwnd)
{
    if (!g_renderer || g_edit.pixels.empty()) return {};
    RECT rc;
    GetClientRect(hwnd, &rc);
    float availW = static_cast<float>(rc.right)  - g_viewState.panelAnimWidth;
    float availH = static_cast<float>(rc.bottom) - g_viewState.stripAnimHeight;
    float imgW   = static_cast<float>(g_edit.width);
    float imgH   = static_cast<float>(g_edit.height);
    if (imgW <= 0.0f || imgH <= 0.0f) return {};
    float fitScale   = min(availW / imgW, availH / imgH);
    float finalScale = fitScale * g_viewState.zoomFactor;
    float destW = imgW * finalScale;
    float destH = imgH * finalScale;
    float destX = (availW - destW) * 0.5f + g_viewState.panX;
    float destY = (availH - destH) * 0.5f + g_viewState.panY;
    return D2D1::RectF(destX, destY, destX + destW, destY + destH);
}

// Kırpma modunu aç — tam görüntü ile başlar, normalize oran korunur
static void DoOpenCropDialog(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;
    // Zoom/pan hedefini sıfırla — animasyonlu olarak fit'e döner
    if (g_viewState.zoomTarget != 1.0f || g_viewState.panXTarget != 0.0f || g_viewState.panYTarget != 0.0f)
    {
        g_viewState.zoomTarget  = 1.0f;
        g_viewState.panXTarget  = 0.0f;
        g_viewState.panYTarget  = 0.0f;
        StartZoomAnim(hwnd);
    }
    g_viewState.cropX0            = 0.0f;
    g_viewState.cropY0            = 0.0f;
    g_viewState.cropX1            = 1.0f;
    g_viewState.cropY1            = 1.0f;
    g_viewState.cropAspectMode    = 0;
    g_viewState.cropDlgHoverBtn   = 0;
    g_viewState.cropDlgPressedBtn = 0;
    g_viewState.showCropDialog    = true;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    KillTimer(hwnd, kDialogFadeTimerID);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Kırpma onay — normalize koordinatları piksele çevir ve kırp
static void DoApplyCrop(HWND hwnd)
{
    if (g_edit.pixels.empty()) return;
    float nx0 = g_viewState.cropX0, ny0 = g_viewState.cropY0;
    float nx1 = g_viewState.cropX1, ny1 = g_viewState.cropY1;
    if (nx0 > nx1) { float t = nx0; nx0 = nx1; nx1 = t; }
    if (ny0 > ny1) { float t = ny0; ny0 = ny1; ny1 = t; }

    const UINT x0 = static_cast<UINT>(nx0 * static_cast<float>(g_edit.width)  + 0.5f);
    const UINT y0 = static_cast<UINT>(ny0 * static_cast<float>(g_edit.height) + 0.5f);
    const UINT x1 = static_cast<UINT>(nx1 * static_cast<float>(g_edit.width)  + 0.5f);
    const UINT y1 = static_cast<UINT>(ny1 * static_cast<float>(g_edit.height) + 0.5f);

    g_viewState.showCropDialog    = false;
    g_viewState.cropDlgHoverBtn   = 0;
    g_viewState.cropDlgPressedBtn = 0;

    if (x1 <= x0 + 1 || y1 <= y0 + 1)
    {
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }

    CropPixelsRect(g_edit.pixels, g_edit.width, g_edit.height, x0, y0, x1, y1);
    g_edit.isDirty        = true;
    if (!g_viewState.editDirty) { g_viewState.saveBarAlpha = 0.0f; QueryPerformanceCounter(&g_saveBarFadeLastTime); KillTimer(hwnd, kSaveBarFadeTimerID); SetTimer(hwnd, kSaveBarFadeTimerID, kAnimIntervalMs, nullptr); }
    g_viewState.editDirty = true;
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    DoApplyEdit(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Kırpma rect'ini oran moduna göre kare hale getir (cx0/cy0 sabit, cx1/cy1 ayarlanır)
static void ApplyCropAspectConstraint(float imgW, float imgH)
{
    if (g_viewState.cropAspectMode == 0) return;

    float ratioW = 1.0f, ratioH = 1.0f;
    switch (g_viewState.cropAspectMode) {
        case 1: ratioW = 1.0f; ratioH = 1.0f; break;
        case 2: ratioW = 4.0f; ratioH = 3.0f; break;
        case 3: ratioW = 3.0f; ratioH = 2.0f; break;
        case 4: ratioW = 16.0f; ratioH = 9.0f; break;
    }

    // Piksel koordinatında mevcut seçim genişlik/yüksekliği
    float selW = (g_viewState.cropX1 - g_viewState.cropX0) * imgW;
    float selH = (g_viewState.cropY1 - g_viewState.cropY0) * imgH;
    if (selW <= 0.0f || selH <= 0.0f) return;

    // Daha büyük olan boyutu baz al, diğerini oran ile hesapla
    float newWpx = selW;
    float newHpx = selW * ratioH / ratioW;
    if (newHpx > selH) { newHpx = selH; newWpx = selH * ratioW / ratioH; }

    // Normalize
    float newW = newWpx / imgW;
    float newH = newHpx / imgH;

    // Mevcut seçimin merkezi etrafında ortala, sınırları kırp
    float centerX = (g_viewState.cropX0 + g_viewState.cropX1) * 0.5f;
    float centerY = (g_viewState.cropY0 + g_viewState.cropY1) * 0.5f;
    float halfW   = newW * 0.5f;
    float halfH   = newH * 0.5f;
    if (centerX - halfW < 0.0f) centerX = halfW;
    if (centerX + halfW > 1.0f) centerX = 1.0f - halfW;
    if (centerY - halfH < 0.0f) centerY = halfH;
    if (centerY + halfH > 1.0f) centerY = 1.0f - halfH;
    g_viewState.cropX0 = centerX - halfW;
    g_viewState.cropY0 = centerY - halfH;
    g_viewState.cropX1 = centerX + halfW;
    g_viewState.cropY1 = centerY + halfH;
}

// Drag sırasında oran kilidi — sürüklenen tutamaca göre karşı köşeyi/kenarı sabit tutar
static void ApplyCropAspectConstraintDrag(float imgW, float imgH, int handle)
{
    if (g_viewState.cropAspectMode == 0 || handle == 9) return;

    float ratioW = 1.0f, ratioH = 1.0f;
    switch (g_viewState.cropAspectMode) {
        case 1: ratioW = 1.0f;  ratioH = 1.0f;  break;
        case 2: ratioW = 4.0f;  ratioH = 3.0f;  break;
        case 3: ratioW = 3.0f;  ratioH = 2.0f;  break;
        case 4: ratioW = 16.0f; ratioH = 9.0f;  break;
        default: return;
    }

    float& x0 = g_viewState.cropX0;
    float& y0 = g_viewState.cropY0;
    float& x1 = g_viewState.cropX1;
    float& y1 = g_viewState.cropY1;

    float selWpx = (x1 - x0) * imgW;
    float selHpx = (y1 - y0) * imgH;
    if (selWpx <= 0.0f || selHpx <= 0.0f) return;

    auto hFromW = [&](float w) { return w * ratioH / ratioW; };
    auto wFromH = [&](float h) { return h * ratioW / ratioH; };

    // Köşeler: her iki boyutu da oran kilitli (küçük olanı baz al)
    auto fitCorner = [&](float& outW, float& outH) {
        outW = selWpx; outH = hFromW(selWpx);
        if (outH > selHpx) { outH = selHpx; outW = wFromH(selHpx); }
    };

    float nW, nH;
    switch (handle) {
    case 1:  // TL — BR sabit
        fitCorner(nW, nH);
        x0 = x1 - nW / imgW;  y0 = y1 - nH / imgH;
        break;
    case 2:  // TR — BL sabit
        fitCorner(nW, nH);
        x1 = x0 + nW / imgW;  y0 = y1 - nH / imgH;
        break;
    case 3:  // BL — TR sabit
        fitCorner(nW, nH);
        x0 = x1 - nW / imgW;  y1 = y0 + nH / imgH;
        break;
    case 4:  // BR — TL sabit
        fitCorner(nW, nH);
        x1 = x0 + nW / imgW;  y1 = y0 + nH / imgH;
        break;
    case 5: {  // üst kenar — alt + yatay merkez
        nH = selHpx;  nW = wFromH(nH);
        float cx = (x0 + x1) * 0.5f, hw = nW * 0.5f / imgW;
        x0 = max(0.0f, cx - hw);  x1 = min(1.0f, cx + hw);
        y0 = y1 - nH / imgH;
        break;
    }
    case 6: {  // alt kenar — üst + yatay merkez
        nH = selHpx;  nW = wFromH(nH);
        float cx = (x0 + x1) * 0.5f, hw = nW * 0.5f / imgW;
        x0 = max(0.0f, cx - hw);  x1 = min(1.0f, cx + hw);
        y1 = y0 + nH / imgH;
        break;
    }
    case 7: {  // sol kenar — sağ + dikey merkez
        nW = selWpx;  nH = hFromW(nW);
        float cy = (y0 + y1) * 0.5f, hh = nH * 0.5f / imgH;
        y0 = max(0.0f, cy - hh);  y1 = min(1.0f, cy + hh);
        x0 = x1 - nW / imgW;
        break;
    }
    case 8: {  // sağ kenar — sol + dikey merkez
        nW = selWpx;  nH = hFromW(nW);
        float cy = (y0 + y1) * 0.5f, hh = nH * 0.5f / imgH;
        y0 = max(0.0f, cy - hh);  y1 = min(1.0f, cy + hh);
        x1 = x0 + nW / imgW;
        break;
    }
    }
}

static void DoOpenRotateFreeDialog(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;
    g_viewState.rotateFreeAngle        = 0.0f;
    g_viewState.rotateFreeDlgHoverBtn  = 0;
    g_viewState.rotateFreeDlgPressBtn  = 0;
    g_viewState.showRotateFreeDialog   = true;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    KillTimer(hwnd, kDialogFadeTimerID);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void DoApplyRotateFree(HWND hwnd)
{
    if (g_edit.pixels.empty()) return;
    float angle = g_viewState.rotateFreeAngle;
    g_viewState.showRotateFreeDialog  = false;
    g_viewState.rotateFreeDlgHoverBtn = 0;
    g_viewState.rotateFreeDlgPressBtn = 0;
    if (fabsf(angle) < 0.001f)
    {
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    RotatePixelsFree(g_edit.pixels, g_edit.width, g_edit.height, angle);

    // Otomatik kırpma: siyah köşeleri gider (Lightroom/ACR davranışı)
    // crop = (W·cosθ − H·sinθ) / cos2θ,  (H·cosθ − W·sinθ) / cos2θ
    {
        const float rad  = fabsf(angle) * 3.14159265f / 180.0f;
        const float cosA = cosf(rad);
        const float sinA = sinf(rad);
        const float cos2 = cosf(2.0f * rad);
        if (cos2 > 0.001f)
        {
            const float W = static_cast<float>(g_edit.width);
            const float H = static_cast<float>(g_edit.height);
            const auto  cropW = static_cast<UINT>((W * cosA - H * sinA) / cos2);
            const auto  cropH = static_cast<UINT>((H * cosA - W * sinA) / cos2);
            if (cropW > 0 && cropH > 0 && cropW < g_edit.width && cropH < g_edit.height)
                CropPixelsCenter(g_edit.pixels, g_edit.width, g_edit.height, cropW, cropH);
        }
    }

    g_edit.isDirty        = true;
    if (!g_viewState.editDirty) { g_viewState.saveBarAlpha = 0.0f; QueryPerformanceCounter(&g_saveBarFadeLastTime); KillTimer(hwnd, kSaveBarFadeTimerID); SetTimer(hwnd, kSaveBarFadeTimerID, kAnimIntervalMs, nullptr); }
    g_viewState.editDirty = true;
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    DoApplyEdit(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// ─── Piksel boyutlandırma ─────────────────────────────────────────────────────

static void ResizePixels(std::vector<uint8_t>& pixels, UINT& w, UINT& h, UINT newW, UINT newH)
{
    if (newW == 0 || newH == 0 || (newW == w && newH == h)) return;

    struct Span { UINT first; std::vector<float> weights; };
    auto spans = [](UINT in, UINT out) {
        std::vector<Span> v(out);
        const double scale = double(in) / out, radius = (std::max)(1.0, scale);
        for (UINT i = 0; i < out; ++i)
        {
            const double center = (i + 0.5) * scale - 0.5;
            const int lo = (std::max)(0, int(std::ceil(center - radius)));
            const int hi = (std::min)(int(in) - 1, int(std::floor(center + radius)));
            double sum = 0;
            for (int j = lo; j <= hi; ++j) sum += 1.0 - std::abs(j - center) / radius;
            v[i].first = UINT(lo);
            for (int j = lo; j <= hi; ++j) v[i].weights.push_back(float((1.0 - std::abs(j - center) / radius) / sum));
        }
        return v;
    };

    const size_t row = size_t(newW) * 4;
    std::vector<float> wide(row * h);
    const auto cols = spans(w, newW);
    for (UINT y = 0; y < h; ++y)
    {
        const uint8_t* s = &pixels[size_t(y) * w * 4];
        float*         d = &wide[y * row];
        for (const auto& span : cols)
        {
            const uint8_t* p = s + size_t(span.first) * 4;
            float sum[4] = {};
            for (float k : span.weights) { for (int c = 0; c < 4; ++c) sum[c] += k * p[c]; p += 4; }
            for (int c = 0; c < 4; ++c) *d++ = sum[c];
        }
    }

    std::vector<uint8_t> dst(row * newH);
    std::vector<float>   line(row);
    const auto rows = spans(h, newH);
    for (UINT y = 0; y < newH; ++y)
    {
        std::fill(line.begin(), line.end(), 0.0f);
        const float* s = &wide[rows[y].first * row];
        for (float k : rows[y].weights) { for (size_t i = 0; i < row; ++i) line[i] += k * s[i]; s += row; }
        for (size_t i = 0; i < row; ++i) dst[y * row + i] = static_cast<uint8_t>((std::min)(255.0f, line[i] + 0.5f));
    }
    pixels = std::move(dst);
    w = newW;
    h = newH;
}

// Resize dialog'u aç — mevcut g_edit boyutlarını başlangıç değerleri olarak kullan
static void DoOpenResizeDialog(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;

    g_viewState.resizeOrigW    = int(g_edit.width);
    g_viewState.resizeOrigH    = int(g_edit.height);
    g_viewState.resizeW        = int(g_edit.width);
    g_viewState.resizeH        = int(g_edit.height);
    g_viewState.resizePct      = 100;
    g_viewState.resizeMode     = 0;
    g_viewState.resizeLockAspect = true;
    g_viewState.resizeDlgHoverBtn   = 0;
    g_viewState.resizeDlgPressedBtn = 0;
    g_viewState.showResizeDialog    = true;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    KillTimer(hwnd, kDialogFadeTimerID);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Resize onaylandı — pikselleri boyutlandır, düzenlemeyi uygula
static void DoResizeConfirmed(HWND hwnd)
{
    UINT tw = static_cast<UINT>(max(1, g_viewState.resizeW));
    UINT th = static_cast<UINT>(max(1, g_viewState.resizeH));
    ResizePixels(g_edit.pixels, g_edit.width, g_edit.height, tw, th);
    g_edit.isDirty        = true;
    if (!g_viewState.editDirty) { g_viewState.saveBarAlpha = 0.0f; QueryPerformanceCounter(&g_saveBarFadeLastTime); KillTimer(hwnd, kSaveBarFadeTimerID); SetTimer(hwnd, kSaveBarFadeTimerID, kAnimIntervalMs, nullptr); }
    g_viewState.editDirty = true;
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    g_viewState.showResizeDialog = false;
    DoApplyEdit(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Resize dialog buton ID'sine göre değer güncelleme
static void ResizeDlgAdjust(HWND /*hwnd*/, int btnId)
{
    const int origW = g_viewState.resizeOrigW;
    const int origH = g_viewState.resizeOrigH;
    const bool lock = g_viewState.resizeLockAspect;

    if (g_viewState.resizeMode == 0)   // piksel modu
    {
        constexpr int kStep = 10;
        if (btnId == 5)   // W azalt
        {
            g_viewState.resizeW = max(1, g_viewState.resizeW - kStep);
            if (lock && origW > 0)
                g_viewState.resizeH = max(1, int(g_viewState.resizeW * float(origH) / float(origW) + 0.5f));
        }
        else if (btnId == 6)  // W artır
        {
            g_viewState.resizeW = g_viewState.resizeW + kStep;
            if (lock && origW > 0)
                g_viewState.resizeH = max(1, int(g_viewState.resizeW * float(origH) / float(origW) + 0.5f));
        }
        else if (btnId == 7)  // H azalt
        {
            g_viewState.resizeH = max(1, g_viewState.resizeH - kStep);
            if (lock && origH > 0)
                g_viewState.resizeW = max(1, int(g_viewState.resizeH * float(origW) / float(origH) + 0.5f));
        }
        else if (btnId == 8)  // H artır
        {
            g_viewState.resizeH = g_viewState.resizeH + kStep;
            if (lock && origH > 0)
                g_viewState.resizeW = max(1, int(g_viewState.resizeH * float(origW) / float(origH) + 0.5f));
        }
    }
    else  // yüzde modu
    {
        constexpr int kStep = 5;
        if (btnId == 5)
            g_viewState.resizePct = max(1, g_viewState.resizePct - kStep);
        else if (btnId == 6)
            g_viewState.resizePct = min(1000, g_viewState.resizePct + kStep);

        g_viewState.resizeW = max(1, int(origW * g_viewState.resizePct / 100.0f + 0.5f));
        g_viewState.resizeH = max(1, int(origH * g_viewState.resizePct / 100.0f + 0.5f));
    }
}

static void DoDeleteConfirmed(HWND hwnd)
{
    const std::wstring path = g_edit.filePath;
    std::wstring pathDblNull = path + L'\0' + L'\0';
    SHFILEOPSTRUCTW fos = {};
    fos.hwnd   = hwnd;
    fos.wFunc  = FO_DELETE;
    fos.pFrom  = pathDblNull.c_str();
    fos.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;

    if (SHFileOperationW(&fos) == 0 && !fos.fAnyOperationsAborted)
    {
        ForgetFile(path);

        std::wstring nextPath = g_navigator->refresh();

        if (g_navigator->empty())
            ShowNothing(hwnd);
        else
        {
            NavigateTo(hwnd, nextPath);
        }
    }
}

static void LeavePhoto(HWND hwnd, std::function<void()> go)
{
    if (!g_edit.isDirty || g_savingEdit)
    {
        go();
        return;
    }
    g_leave = std::move(go);
    g_viewState.showResizeDialog = g_viewState.showRotateFreeDialog = g_viewState.showCropDialog = false;
    g_viewState.showConvertDialog = g_viewState.showDeleteConfirmDialog = g_viewState.showShortcuts = false;
    g_viewState.noticeKind = 4;
    g_viewState.showUnsavedWarningDialog = true;
    g_viewState.deleteDlgHoverBtn = g_viewState.deleteDlgPressedBtn = 0;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static bool IsLeaveDialogOpen() { return g_viewState.showUnsavedWarningDialog && g_viewState.noticeKind == 4; }

static int HitTestLeaveDlg(float x, float y)
{
    if (!g_renderer || !g_renderer->IsDeleteDialogVisible()) return 0;
    auto in = [&](const D2D1_RECT_F& r) { return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom; };
    return in(g_renderer->GetDlgCancelRect()) ? 1 : in(g_renderer->GetDlgDeleteRect()) ? 2 : in(g_renderer->GetDlgDiscardRect()) ? 3 : 0;
}

static void DoSave(HWND hwnd);

// 1 = cancel, 2 = save, 3 = discard
static void AnswerLeaveDlg(HWND hwnd, int button)
{
    auto go = std::move(g_leave);
    g_leave = nullptr;
    g_viewState.showUnsavedWarningDialog = false;
    g_viewState.deleteDlgHoverBtn = g_viewState.deleteDlgPressedBtn = 0;
    InvalidateRect(hwnd, nullptr, FALSE);
    if (button == 2)
    {
        DoSave(hwnd);
        if (g_savingEdit) g_leaveAfterSave = std::move(go);
    }
    else if (button == 3)
    {
        g_edit.isDirty = false;
        g_edit.pixels.clear();   // still the edited pixels; must not reach the decode cache
        g_viewState.editDirty = false;
        go();
    }
}

static void DoDelete(HWND hwnd)
{
    if (g_edit.filePath.empty()) return;
    if (!g_navigator || g_navigator->empty()) return;
    if (RefuseWhileSaving(hwnd)) return;

    if (g_edit.isDirty)
    {
        g_viewState.noticeKind = 0;
        g_viewState.showUnsavedWarningDialog = true;
        g_viewState.dialogAlpha = 0.0f;
        QueryPerformanceCounter(&g_dialogFadeLastTime);
        KillTimer(hwnd, kDialogFadeTimerID);
        SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }

    g_viewState.showDeleteConfirmDialog = true;
    g_viewState.deleteDlgHoverBtn       = 0;
    g_viewState.deleteDlgPressedBtn     = 0;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    KillTimer(hwnd, kDialogFadeTimerID);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void DoDiscard(HWND hwnd)
{
    if (!g_edit.isDirty) return;
    if (RefuseWhileSaving(hwnd)) return;
    g_edit.isDirty         = false;
    g_edit.pixels.clear();   // still the edited pixels; must not reach the decode cache
    g_viewState.editDirty  = false;
    g_viewState.saveBarAlpha = 0.0f;
    KillTimer(hwnd, kSaveBarFadeTimerID);
    g_viewState.editToolbarAlpha = 1.0f;
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    SetTimer(hwnd, kEditToolbarIdleTimerID, 2000, nullptr);
    // Orijinali yeniden decode et; WM_DECODE_DONE g_edit'i temizlenmiş pikselle yeniler
    g_viewState.zoomFactor = g_viewState.zoomTarget = 1.0f;
    g_viewState.panX = g_viewState.panXTarget = 0.0f;
    g_viewState.panY = g_viewState.panYTarget = 0.0f;
    KillTimer(hwnd, kZoomAnimTimerID);
    StartDecode(hwnd, g_edit.filePath);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void DoSaveAs(HWND hwnd);

static void DoSave(HWND hwnd)
{
    if (!g_edit.isDirty || g_edit.pixels.empty()) return;
    if (RefuseWhileSaving(hwnd)) return;
    if (!CanOverwriteImage(g_edit.filePath, g_edit.format)) { DoSaveAs(hwnd); return; }

    g_isSaving.store(true);
    g_savingEdit = true;
    ShowToast(hwnd, L"Saving…", 0);
    auto* r    = new SaveDoneResult();
    r->generation = g_decodeGeneration.load();
    r->isSaveAs  = false;
    r->savedPath = g_edit.filePath;
    r->origPath  = g_edit.filePath;
    r->format    = g_edit.format;

    // Arka plan kayıt: pikselleri kopyala, UI thread bloklanmaz
    auto pixels = g_edit.pixels;
    UINT w = g_edit.width, h = g_edit.height;
    std::thread([hwnd, r, pixels = std::move(pixels), w, h]() mutable {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        r->success = SaveImage(r->savedPath, r->format, pixels.data(), w, h, r->origPath);
        r->pixels = std::move(pixels); r->width = w; r->height = h;
        CoUninitialize();
        PostMessage(hwnd, WM_SAVE_DONE, 0, reinterpret_cast<LPARAM>(r));
    }).detach();
}

static void DoSaveAs(HWND hwnd)
{
    if (!g_edit.isDirty || g_edit.pixels.empty()) return;
    if (RefuseWhileSaving(hwnd)) return;

    std::wstring newPath = ShowSaveAsDialog(hwnd, g_edit.filePath);
    if (newPath.empty()) return;
    std::wstring fmt = GetFormatFromPath(newPath);

    g_isSaving.store(true);
    g_savingEdit = true;
    ShowToast(hwnd, L"Saving…", 0);
    auto* r    = new SaveDoneResult();
    r->generation = g_decodeGeneration.load();
    r->isSaveAs  = true;
    r->savedPath = newPath;
    r->origPath  = g_edit.filePath;
    r->format    = fmt;

    auto pixels   = g_edit.pixels;
    UINT w = g_edit.width, h = g_edit.height;
    std::wstring srcPath = g_edit.filePath;
    std::thread([hwnd, r, pixels = std::move(pixels), w, h, srcPath]() mutable {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        r->success = SaveImage(r->savedPath, r->format, pixels.data(), w, h, srcPath);
        r->pixels = std::move(pixels); r->width = w; r->height = h;
        CoUninitialize();
        PostMessage(hwnd, WM_SAVE_DONE, 0, reinterpret_cast<LPARAM>(r));
    }).detach();
}

static double g_toastStartMs = 0.0;
static UINT   g_toastHoldMs  = 0;

static void Timer_Toast(HWND hwnd)
{
    constexpr double kFadeMs = 260.0;
    const double age  = NowMs() - g_toastStartMs;
    const double left = Toast::EnterMs + g_toastHoldMs - age;
    g_viewState.toastAgeMs = static_cast<float>((std::min)(age, double(Toast::EnterMs)));
    g_viewState.toastAlpha = 1.0f;
    KillTimer(hwnd, kToastTimerID);
    if (age < Toast::EnterMs)
        SetTimer(hwnd, kToastTimerID, kAnimIntervalMs, nullptr);
    else if (g_toastHoldMs && left > 0)
        SetTimer(hwnd, kToastTimerID, static_cast<UINT>(left) + 1, nullptr);
    else if (g_toastHoldMs)
    {
        g_viewState.toastAlpha = static_cast<float>((std::max)(0.0, 1.0 + left / kFadeMs));
        if (g_viewState.toastAlpha > 0.0f) SetTimer(hwnd, kToastTimerID, kAnimIntervalMs, nullptr);
        else                               g_viewState.toastText.clear();
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void ShowToast(HWND hwnd, std::wstring text, UINT holdMs, bool done)
{
    const bool progress = !holdMs && !g_viewState.toastText.empty();
    g_viewState.toastText = std::move(text);
    g_viewState.toastDone = done;
    g_toastHoldMs  = holdMs;
    g_toastStartMs = NowMs() - (progress ? Toast::EnterMs : 0.0);
    Timer_Toast(hwnd);
}

static double g_refusedUntilMs = 0.0;

static bool RefuseWhileSaving(HWND hwnd)
{
    if (!g_isSaving.load()) return false;
    ShowToast(hwnd, g_batchRunning.load() ? L"Still converting the folder. Press Esc to stop it."
                                          : L"Still saving, try again in a moment", kToastHoldMs);
    g_refusedUntilMs = NowMs() + kToastHoldMs;
    return true;
}

static int g_convertQuality[kConvertFormatCount] = {};
static bool ExtMatchesConvertFormat(const std::wstring& ext, const ConvertFormatInfo& fi);

static std::wstring ConvertQualityKey(int format)
{
    return std::wstring(L"ConvertQuality") + kConvertFormats[format].format;
}

static void LoadConvertSettings()
{
    Settings s(false);
    int val;
    for (int i = 0; i < kConvertFormatCount; ++i)
    {
        const int def = kConvertFormats[i].defaultQuality;
        g_convertQuality[i] = def > 0 && s.Get(ConvertQualityKey(i).c_str(), val) && val >= 1 && val <= 100 ? val : def;
    }
    if (s.Get(L"ConvertFormat", val) && val >= 0 && val < kConvertFormatCount
        && !ExtMatchesConvertFormat(g_edit.filePath.substr(g_edit.filePath.rfind(L'.') + 1), kConvertFormats[val]))
        g_viewState.convertFormat = val;
    g_viewState.convertLossless     = s.Get(L"ConvertLossless", val) && val == 1;
    g_viewState.convertFlattenBlack = s.Get(L"ConvertBlackFill", val) && val == 1;
    g_viewState.convertLosslessJpeg = !s.Get(L"ConvertLosslessJpeg", val) || val != 0;
    g_viewState.convertQuality      = g_convertQuality[g_viewState.convertFormat];
}

static void SaveConvertSettings()
{
    const int f = g_viewState.convertFormat;
    Settings s(true);
    s.Set(L"ConvertFormat", f);
    if (CanRepackJpeg(g_viewState))
        s.Set(L"ConvertLosslessJpeg", g_viewState.convertLosslessJpeg);
    if (kConvertFormats[f].defaultQuality > 0)
        s.Set(ConvertQualityKey(f).c_str(), g_viewState.convertQuality);
    s.Set(L"ConvertLossless", g_viewState.convertLossless);
    s.Set(L"ConvertBlackFill", g_viewState.convertFlattenBlack);
}

static void SelectConvertFormat(int format)
{
    if (format == g_viewState.convertFormat) return;
    g_convertQuality[g_viewState.convertFormat] = g_viewState.convertQuality;
    g_viewState.convertFormat  = format;
    g_viewState.convertQuality = g_convertQuality[format];
}

static bool IsJpegPath(const std::wstring& path);

static bool IsModalOpen()
{
    return g_viewState.showResizeDialog || g_viewState.showRotateFreeDialog
        || g_viewState.showCropDialog   || g_viewState.showDeleteConfirmDialog
        || g_viewState.showUnsavedWarningDialog || g_viewState.showConvertDialog
        || g_viewState.showShortcuts;
}

static void DoOpenConvertDialog(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_viewState.editIsAnimated) return;
    if (RefuseWhileSaving(hwnd)) return;

    bool hasAlpha = false;
    for (size_t i = 3; i < g_edit.pixels.size(); i += 4)
        if (g_edit.pixels[i] < 255) { hasAlpha = true; break; }

    const bool srcIsJpeg = _wcsicmp(g_edit.format.c_str(), L"JPEG") == 0;
    g_viewState.convertFormat        = srcIsJpeg ? 1 : 0;
    g_viewState.convertRepack        = g_edit.isDirty ? JpegRepack::None : DetectJpegRepack(g_edit.filePath);
    LoadConvertSettings();
    g_viewState.convertHasAlpha      = hasAlpha;
    g_viewState.convertSize          = 0;
    g_viewState.convertWholeFolder   = false;
    g_viewState.convertFolderJpegs   = 0;
    if (g_navigator)
        for (const auto& f : g_navigator->files()) g_viewState.convertFolderJpegs += IsJpegPath(f);
    g_viewState.convertSrcW          = static_cast<int>(g_edit.width);
    g_viewState.convertSrcH          = static_cast<int>(g_edit.height);
    g_viewState.convertDlgHoverBtn   = 0;
    g_viewState.convertDlgPressedBtn = 0;
    g_viewState.showConvertDialog    = true;
    g_viewState.dialogAlpha = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    KillTimer(hwnd, kDialogFadeTimerID);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void CloseConvertDialog(HWND hwnd)
{
    g_viewState.showConvertDialog    = false;
    g_viewState.convertDlgHoverBtn   = 0;
    g_viewState.convertDlgPressedBtn = 0;
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void ConvertDlgAdjust(int btnId)
{
    constexpr int kStep = 5;
    if (btnId == 3)      g_viewState.convertQuality = max(1,   g_viewState.convertQuality - kStep);
    else if (btnId == 4) g_viewState.convertQuality = min(100, g_viewState.convertQuality + kStep);
}

static LRESULT On_WM_BATCH_PROGRESS(HWND hwnd, WPARAM done, LPARAM total)
{
    if (g_batchRunning.load() && (g_batchCancel.load() || NowMs() >= g_refusedUntilMs))
        ShowToast(hwnd, g_batchCancel.load() ? std::wstring(L"Stopping…")
            : L"Converting " + std::to_wstring((std::min)(static_cast<LPARAM>(done) + 1, total)) + L" of " + std::to_wstring(total)
              + L" (Esc to stop)", 0);
    return 0;
}

static bool ExtMatchesConvertFormat(const std::wstring& ext, const ConvertFormatInfo& fi)
{
    if (_wcsicmp(ext.c_str(), fi.ext) == 0) return true;
    const std::wstring f = fi.format;
    if (f == L"JPEG") return _wcsicmp(ext.c_str(), L"jpeg") == 0;
    if (f == L"HEIC") return _wcsicmp(ext.c_str(), L"heif") == 0;
    if (f == L"TIFF") return _wcsicmp(ext.c_str(), L"tif") == 0;
    return false;
}

static std::wstring ShowConvertSaveDialog(HWND hwnd, const std::wstring& srcPath,
                                           const ConvertFormatInfo& fi, const std::wstring& sameNameSuffix)
{
    const auto slash = srcPath.find_last_of(L"\\/");
    const std::wstring dir  = (slash != std::wstring::npos) ? srcPath.substr(0, slash) : L"";
    const std::wstring name = (slash != std::wstring::npos) ? srcPath.substr(slash + 1) : srcPath;
    const auto dot = name.rfind(L'.');
    const std::wstring stem = (dot != std::wstring::npos) ? name.substr(0, dot) : name;

    // Suggesting the source's own name would put one Yes between the user and a lost original
    const bool sameName = dot != std::wstring::npos && ExtMatchesConvertFormat(name.substr(dot + 1), fi);
    wchar_t buf[MAX_PATH] = {};
    wcsncpy_s(buf, (stem + (sameName ? sameNameSuffix : L"") + L'.' + fi.ext).c_str(), MAX_PATH - 1);

    std::wstring filter = fi.label;
    filter.push_back(L'\0');
    filter.append(L"*.").append(fi.ext);
    filter.push_back(L'\0');

    OPENFILENAMEW ofn = {};
    ofn.lStructSize     = sizeof(ofn);
    ofn.hwndOwner       = hwnd;
    ofn.lpstrFile       = buf;
    ofn.nMaxFile        = MAX_PATH;
    ofn.lpstrFilter     = filter.c_str();
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.lpstrDefExt     = fi.ext;
    ofn.lpstrTitle      = L"Convert to";
    ofn.Flags           = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

    if (!GetSaveFileNameW(&ofn)) return L"";

    std::wstring result = buf;
    const auto rdot = result.rfind(L'.');
    const auto rsep = result.find_last_of(L"\\/");
    const bool hasExt = (rdot != std::wstring::npos) && (rsep == std::wstring::npos || rdot > rsep);
    if (hasExt && ExtMatchesConvertFormat(result.substr(rdot + 1), fi)) return result;

    const std::wstring corrected = (hasExt ? result.substr(0, rdot) : result) + L'.' + fi.ext;
    if (GetFileAttributesW(corrected.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        const std::wstring msg = corrected.substr(corrected.find_last_of(L"\\/") + 1)
                               + L" already exists.\nDo you want to overwrite it?";
        if (MessageBoxW(hwnd, msg.c_str(), L"Confirm Overwrite", MB_YESNO | MB_ICONWARNING) != IDYES)
            return L"";
    }
    return corrected;
}

static bool IsJpegPath(const std::wstring& path)
{
    const auto dot = path.rfind(L'.');
    return dot != std::wstring::npos && ExtMatchesConvertFormat(path.substr(dot + 1), kConvertFormats[0]);
}

struct BatchItem { std::wstring source, target; };

static std::vector<BatchItem> PlanJpegBatch(const std::vector<std::wstring>& files, const std::wstring& outDir)
{
    std::vector<BatchItem> plan;
    std::unordered_set<std::wstring> taken;
    for (const auto& f : files)
    {
        if (!IsJpegPath(f)) continue;
        const std::wstring name = f.substr(f.find_last_of(L"\\/") + 1);
        auto key = [](std::wstring s) { CharLowerW(s.data()); return s; };
        std::wstring out = name.substr(0, name.rfind(L'.')) + L".jxl";
        if (!taken.insert(key(out)).second) taken.insert(key(out = name + L".jxl"));
        plan.push_back({ f, outDir + L"\\" + out });
    }
    return plan;
}

static int64_t FileSizeOf(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<int64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

static bool SameWriteTime(const std::wstring& a, const std::wstring& b)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{}, fb{};
    return GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &fa)
        && GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fb)
        && CompareFileTime(&fa.ftLastWriteTime, &fb.ftLastWriteTime) == 0;
}

static void CopyFileTimes(const std::wstring& from, const std::wstring& to)
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &fad)) return;
    HANDLE h = CreateFileW(to.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFileTime(h, &fad.ftCreationTime, nullptr, &fad.ftLastWriteTime);
    CloseHandle(h);
}

static std::wstring BatchSummary(const BatchTotals& t)
{
    std::wstring s = t.stopped ? L"Stopped. " : L"";
    if (t.saved)
    {
        s += std::to_wstring(t.saved) + (t.saved == 1 ? L" photo" : L" photos") + L" saved in the JXL folder";
        if (t.bytesBefore > t.bytesAfter)
            s += L", " + std::to_wstring((t.bytesBefore - t.bytesAfter) * 100 / t.bytesBefore) + L"% smaller";
    }
    else s += L"Nothing converted";
    if (t.existing) s += L" · " + std::to_wstring(t.existing) + L" already there";
    if (t.conflicts) s += L" · " + std::to_wstring(t.conflicts) + L" skipped, a different JXL has that name";
    if (t.failed)   s += L" · " + std::to_wstring(t.failed) + L" could not be converted";
    return s;
}

static void ConvertFolder(HWND hwnd)
{
    const std::wstring outDir = g_navigator->directory() + L"\\JXL";
    auto plan = PlanJpegBatch(g_navigator->files(), outDir);
    SaveConvertSettings();
    CloseConvertDialog(hwnd);
    CreateDirectoryW(outDir.c_str(), nullptr);
    const DWORD attr = GetFileAttributesW(outDir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        ShowToast(hwnd, L"The JXL folder could not be created here", kToastHoldMs);
        return;
    }

    g_batchCancel.store(false);
    g_batchRunning.store(true);
    g_isSaving.store(true);
    On_WM_BATCH_PROGRESS(hwnd, 0, static_cast<LPARAM>(plan.size()));
    std::thread([hwnd, plan = std::move(plan)] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto* r    = new SaveDoneResult();
        r->isBatch = r->success = true;
        BatchTotals& t = r->batch;
        SaveOptions opts;
        opts.losslessJpeg = true;
        for (size_t i = 0; i < plan.size(); ++i)
        {
            if (g_batchCancel.load()) { t.stopped = true; break; }
            const auto& [source, target] = plan[i];
            // Our copies carry the source's time; users delete JPEGs on the strength of "already there"
            if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES)
                ++(SameWriteTime(source, target) ? t.existing : t.conflicts);
            else if (DetectJpegRepack(source) == JpegRepack::ToJxl
                     && SaveImage(target, L"JXL", nullptr, 0, 0, source, opts))
            {
                CopyFileTimes(source, target);
                ++t.saved;
                t.bytesBefore += FileSizeOf(source);
                t.bytesAfter  += FileSizeOf(target);
            }
            else ++t.failed;
            PostMessage(hwnd, WM_BATCH_PROGRESS, i + 1, static_cast<LPARAM>(plan.size()));
        }
        CoUninitialize();
        PostMessage(hwnd, WM_SAVE_DONE, 0, reinterpret_cast<LPARAM>(r));
    }).detach();
}

static void DoConvertConfirmed(HWND hwnd)
{
    if (g_edit.pixels.empty() || g_isSaving.load()) return;
    if (OffersWholeFolder(g_viewState) && g_viewState.convertWholeFolder && g_navigator)
    {
        ConvertFolder(hwnd);
        return;
    }

    const ConvertFormatInfo& fi = kConvertFormats[g_viewState.convertFormat];
    // The dialog pumps messages: the folder watcher can move the view to another photo meanwhile
    auto pixels = g_edit.pixels;
    UINT w = g_edit.width, h = g_edit.height;
    std::wstring srcPath = g_edit.filePath;

    SaveOptions opts;
    opts.quality      = fi.defaultQuality > 0 ? g_viewState.convertQuality : 0;
    opts.lossless     = g_viewState.convertLossless && wcscmp(fi.format, L"WebP") == 0;
    opts.flattenBlack = g_viewState.convertFlattenBlack;
    opts.losslessJpeg = CanRepackJpeg(g_viewState) && g_viewState.convertLosslessJpeg;
    const ConvertDims out = ConvertOutputSize(g_viewState);

    const bool shrinks = out.w != g_viewState.convertSrcW || out.h != g_viewState.convertSrcH;
    const std::wstring suffix = shrinks ? L" (" + std::to_wstring(kConvertSizes[g_viewState.convertSize]) + L")" : L" (copy)";
    const std::wstring target = ShowConvertSaveDialog(hwnd, srcPath, fi, suffix);
    if (target.empty()) return;

    SaveConvertSettings();
    CloseConvertDialog(hwnd);
    SetWindowTextW(hwnd, L"Converting… — Lumina");
    ShowToast(hwnd, L"Converting…", 0);

    g_isSaving.store(true);
    auto* r      = new SaveDoneResult();
    r->isConvert = true;
    r->isRepack  = opts.losslessJpeg;
    r->savedPath = target;
    r->origPath  = srcPath;
    r->format    = fi.format;

    std::thread([hwnd, r, pixels = std::move(pixels), w, h, out, srcPath, opts]() mutable {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ResizePixels(pixels, w, h, out.w, out.h);
        r->success = SaveImage(r->savedPath, r->format, pixels.data(), w, h, srcPath, opts);
        CoUninitialize();
        PostMessage(hwnd, WM_SAVE_DONE, 0, reinterpret_cast<LPARAM>(r));
    }).detach();
}

// --- Tema yardımcıları ---

static bool IsSystemDarkMode()
{
    DWORD value = 1; // varsayılan: açık tema
    DWORD size  = sizeof(value);
    RegGetValueW(
        HKEY_CURRENT_USER,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value == 0; // 0 = koyu tema
}

static void ApplyTitleBarTheme(HWND hwnd)
{
    BOOL dark = IsSystemDarkMode() ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

// ─── WM_TIMER sub-handlers ───────────────────────────────────────────────────

static void Timer_ZoomIndicator(HWND hwnd)
{
    KillTimer(hwnd, kZoomIndicatorTimerID);
    QueryPerformanceCounter(&g_zoomFadeLastTime);
    SetTimer(hwnd, kZoomFadeTimerID, kAnimIntervalMs, nullptr);
}

static void Timer_ZoomFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_zoomFadeLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_zoomFadeLastTime = now;
    dt = min(dt, 0.1f);
    constexpr float kFadeSpeed = 1.5f;
    g_viewState.zoomIndicatorAlpha -= dt * kFadeSpeed;
    if (g_viewState.zoomIndicatorAlpha <= 0.0f)
    {
        g_viewState.zoomIndicatorAlpha = 0.0f;
        KillTimer(hwnd, kZoomFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_TooltipDelay(HWND hwnd)
{
    KillTimer(hwnd, kTooltipDelayTimerID);
    if (g_viewState.editToolbarHoverBtn != 0)
    {
        QueryPerformanceCounter(&g_tooltipFadeLastTime);
        SetTimer(hwnd, kTooltipFadeTimerID, kAnimIntervalMs, nullptr);
    }
}

static void Timer_MapAttrib(HWND hwnd)
{
    KillTimer(hwnd, kMapAttribTimerID);
    if (g_viewState.mapAttribHover)
    {
        g_viewState.mapAttribOpen = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

static void Timer_TooltipFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_tooltipFadeLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_tooltipFadeLastTime = now;
    dt = min(dt, 0.1f);
    constexpr float kFadeSpeed = 10.0f;
    g_viewState.editToolbarTooltipAlpha += dt * kFadeSpeed;
    if (g_viewState.editToolbarTooltipAlpha >= 1.0f)
    {
        g_viewState.editToolbarTooltipAlpha = 1.0f;
        KillTimer(hwnd, kTooltipFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_PanelAnim(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_panelAnimLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_panelAnimLastTime = now;
    dt = min(dt, 0.1f);
    float lerp   = 1.0f - expf(-dt * kPanelAnimSpeed);
    float target = g_viewState.showInfoPanel ? PanelLayout::Width : 0.0f;
    float diff   = target - g_viewState.panelAnimWidth;
    if (fabsf(diff) < 0.5f)
    {
        g_viewState.panelAnimWidth = target;
        KillTimer(hwnd, kPanelAnimTimerID);
    }
    else
    {
        g_viewState.panelAnimWidth += diff * lerp;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_ZoomAnim(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_zoomAnimLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_zoomAnimLastTime = now;
    dt = min(dt, 0.1f);
    float lerp     = 1.0f - expf(-dt * kZoomAnimSpeed);
    float zoomDiff = g_viewState.zoomTarget - g_viewState.zoomFactor;
    float panXDiff = g_viewState.panXTarget - g_viewState.panX;
    float panYDiff = g_viewState.panYTarget - g_viewState.panY;
    if (fabsf(zoomDiff) < 0.0005f && fabsf(panXDiff) < 0.3f && fabsf(panYDiff) < 0.3f)
    {
        g_viewState.zoomFactor = g_viewState.zoomTarget;
        g_viewState.panX       = g_viewState.panXTarget;
        g_viewState.panY       = g_viewState.panYTarget;
        KillTimer(hwnd, kZoomAnimTimerID);
    }
    else
    {
        g_viewState.zoomFactor += zoomDiff * lerp;
        g_viewState.panX       += panXDiff * lerp;
        g_viewState.panY       += panYDiff * lerp;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_Anim(HWND hwnd)
{
    KillTimer(hwnd, kAnimTimerID);
    if (g_renderer && g_renderer->IsAnimated())
    {
        SetTimer(hwnd, kAnimTimerID, AdvanceAnimation(NowMs()), nullptr);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

static void ShowControls(HWND hwnd)
{
    if (!g_viewState.controlsHidden) return;
    g_viewState.controlsHidden = false;
    SetCursor(LoadCursor(nullptr, IDC_ARROW));
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_IndexIdle(HWND hwnd)
{
    KillTimer(hwnd, kIndexIdleTimerID);
    if (g_fullScreen.active && !IsModalOpen() && GetForegroundWindow() == hwnd)
    {
        g_viewState.controlsHidden = true;
        SetCursor(nullptr);
    }
    QueryPerformanceCounter(&g_indexFadeLastTime);
    SetTimer(hwnd, kIndexFadeTimerID, kAnimIntervalMs, nullptr);
}

static void Timer_IndexFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_indexFadeLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_indexFadeLastTime = now;
    dt = min(dt, 0.1f);
    constexpr float kFadeSpeed = 1.5f;
    g_viewState.indexBarAlpha -= dt * kFadeSpeed;
    if (g_viewState.indexBarAlpha <= 0.0f)
    {
        g_viewState.indexBarAlpha = 0.0f;
        KillTimer(hwnd, kIndexFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_StripAnim(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_stripAnimLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_stripAnimLastTime = now;
    dt = min(dt, 0.1f);
    float lerp   = 1.0f - expf(-dt * kStripAnimSpeed);
    float target = g_viewState.showThumbStrip ? StripLayout::OpenH : 0.0f;
    float diff   = target - g_viewState.stripAnimHeight;
    if (fabsf(diff) < 0.5f)
    {
        g_viewState.stripAnimHeight = target;
        KillTimer(hwnd, kStripAnimTimerID);
    }
    else
    {
        g_viewState.stripAnimHeight += diff * lerp;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_CopyFeedback(HWND hwnd)
{
    KillTimer(hwnd, kCopyFeedbackTimerID);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_EditToolbarIdle(HWND hwnd)
{
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    if (!g_viewState.editDirty)
    {
        QueryPerformanceCounter(&g_editToolbarFadeLastTime);
        SetTimer(hwnd, kEditToolbarFadeTimerID, kAnimIntervalMs, nullptr);
    }
}

static void Timer_EditToolbarFade(HWND hwnd)
{
    if (g_viewState.editDirty)
    {
        KillTimer(hwnd, kEditToolbarFadeTimerID);
        return;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - g_editToolbarFadeLastTime.QuadPart)
               / static_cast<float>(g_qpcFreq.QuadPart);
    g_editToolbarFadeLastTime = now;
    dt = min(dt, 0.1f);
    constexpr float kFadeSpeed = 2.0f;
    g_viewState.editToolbarAlpha -= dt * kFadeSpeed;
    if (g_viewState.editToolbarAlpha <= 0.0f)
    {
        g_viewState.editToolbarAlpha = 0.0f;
        KillTimer(hwnd, kEditToolbarFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_DialogFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = min(static_cast<float>(now.QuadPart - g_dialogFadeLastTime.QuadPart)
                   / static_cast<float>(g_qpcFreq.QuadPart), 0.1f);
    g_dialogFadeLastTime = now;
    float lerp = 1.0f - expf(-dt * kDialogFadeSpeed);
    g_viewState.dialogAlpha += (1.0f - g_viewState.dialogAlpha) * lerp;
    if (g_viewState.dialogAlpha >= 0.99f)
    {
        g_viewState.dialogAlpha = 1.0f;
        KillTimer(hwnd, kDialogFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_SaveBarFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = min(static_cast<float>(now.QuadPart - g_saveBarFadeLastTime.QuadPart)
                   / static_cast<float>(g_qpcFreq.QuadPart), 0.1f);
    g_saveBarFadeLastTime = now;
    float lerp = 1.0f - expf(-dt * kSaveBarFadeSpeed);
    g_viewState.saveBarAlpha += (1.0f - g_viewState.saveBarAlpha) * lerp;
    if (g_viewState.saveBarAlpha >= 0.99f)
    {
        g_viewState.saveBarAlpha = 1.0f;
        KillTimer(hwnd, kSaveBarFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_EditMoreFade(HWND hwnd)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = min(static_cast<float>(now.QuadPart - g_editMoreFadeLastTime.QuadPart)
                   / static_cast<float>(g_qpcFreq.QuadPart), 0.1f);
    g_editMoreFadeLastTime = now;
    float lerp   = 1.0f - expf(-dt * kEditMoreFadeSpeed);
    float target = g_viewState.editMoreExpanded ? 1.0f : 0.0f;
    g_viewState.editMoreAlpha += (target - g_viewState.editMoreAlpha) * lerp;
    bool done = g_viewState.editMoreExpanded
                ? (g_viewState.editMoreAlpha >= 0.99f)
                : (g_viewState.editMoreAlpha <= 0.01f);
    if (done)
    {
        g_viewState.editMoreAlpha = target;
        KillTimer(hwnd, kEditMoreFadeTimerID);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void Timer_DirChange(HWND hwnd)
{
    KillTimer(hwnd, kDirChangeTimerID);
    if (g_navigator)
    {
        const std::wstring selected = g_navigator->selected();
        // An unsaved edit, or a copy made with Save As, stays on screen even if the navigator's file is gone
        const bool keepView = g_edit.isDirty
            || (!g_edit.filePath.empty() && GetFileAttributesW(g_edit.filePath.c_str()) != INVALID_FILE_ATTRIBUTES);
        g_navigator->refresh(keepView);
        if (g_navigator->empty() && !keepView)
        {
            if (!selected.empty()) ShowNothing(hwnd);
        }
        else
        {
            g_viewState.imageIndex = g_navigator->empty() ? 0 : g_navigator->index() + 1;
            g_viewState.imageTotal = g_navigator->total();
            if (!keepView && _wcsicmp(g_navigator->selected().c_str(), selected.c_str()) != 0)
            {
                NavigateTo(hwnd, g_navigator->current());
            }
            else
            {
                UpdateStripSlots(hwnd);
                TriggerThumbFetches(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
    }
}

static LRESULT On_WM_TIMER(HWND hwnd, WPARAM wParam)
{
    if      (wParam == kZoomIndicatorTimerID)   Timer_ZoomIndicator(hwnd);
    else if (wParam == kZoomFadeTimerID)         Timer_ZoomFade(hwnd);
    else if (wParam == kTooltipDelayTimerID)     Timer_TooltipDelay(hwnd);
    else if (wParam == kTooltipFadeTimerID)      Timer_TooltipFade(hwnd);
    else if (wParam == kMapAttribTimerID)        Timer_MapAttrib(hwnd);
    else if (wParam == kPanelAnimTimerID)        Timer_PanelAnim(hwnd);
    else if (wParam == kZoomAnimTimerID)         Timer_ZoomAnim(hwnd);
    else if (wParam == kAnimTimerID)             Timer_Anim(hwnd);
    else if (wParam == kIndexIdleTimerID)        Timer_IndexIdle(hwnd);
    else if (wParam == kIndexFadeTimerID)        Timer_IndexFade(hwnd);
    else if (wParam == kStripAnimTimerID)        Timer_StripAnim(hwnd);
    else if (wParam == kCopyFeedbackTimerID)     Timer_CopyFeedback(hwnd);
    else if (wParam == kEditToolbarIdleTimerID)  Timer_EditToolbarIdle(hwnd);
    else if (wParam == kEditToolbarFadeTimerID)  Timer_EditToolbarFade(hwnd);
    else if (wParam == kDialogFadeTimerID)       Timer_DialogFade(hwnd);
    else if (wParam == kSaveBarFadeTimerID)      Timer_SaveBarFade(hwnd);
    else if (wParam == kEditMoreFadeTimerID)     Timer_EditMoreFade(hwnd);
    else if (wParam == kDirChangeTimerID)        Timer_DirChange(hwnd);
    else if (wParam == kToastTimerID)            Timer_Toast(hwnd);
    return 0;
}

// ─── WM_KEYDOWN sub-handlers ─────────────────────────────────────────────────

static bool KeyDown_CropDialog(HWND hwnd, WPARAM wParam)
{
    if (!g_viewState.showCropDialog) return false;
    if (wParam == VK_ESCAPE)
    {
        g_viewState.showCropDialog    = false;
        g_viewState.cropDlgHoverBtn   = 0;
        g_viewState.cropDlgPressedBtn = 0;
        g_cropDragging   = false;
        g_cropDragHandle = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (wParam == VK_RETURN)
        DoApplyCrop(hwnd);
    return true;
}

static bool KeyDown_RotateFreeDlg(HWND hwnd, WPARAM wParam)
{
    if (!g_viewState.showRotateFreeDialog) return false;
    auto clamp45 = [](float a) { return a < -45.0f ? -45.0f : (a > 45.0f ? 45.0f : a); };
    if (wParam == VK_ESCAPE)
    {
        g_viewState.showRotateFreeDialog  = false;
        g_viewState.rotateFreeDlgHoverBtn = 0;
        g_viewState.rotateFreeDlgPressBtn = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (wParam == VK_RETURN)
        DoApplyRotateFree(hwnd);
    else if (wParam == VK_LEFT)
    {
        float step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1.0f : 0.1f;
        g_viewState.rotateFreeAngle = clamp45(g_viewState.rotateFreeAngle - step);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (wParam == VK_RIGHT)
    {
        float step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1.0f : 0.1f;
        g_viewState.rotateFreeAngle = clamp45(g_viewState.rotateFreeAngle + step);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static bool KeyDown_ResizeDlg(HWND hwnd, WPARAM wParam)
{
    if (!g_viewState.showResizeDialog) return false;
    if (wParam == VK_ESCAPE)
    {
        g_viewState.showResizeDialog    = false;
        g_viewState.resizeDlgHoverBtn   = 0;
        g_viewState.resizeDlgPressedBtn = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (wParam == VK_RETURN)
        DoResizeConfirmed(hwnd);
    return true;
}

static bool KeyDown_ConvertDlg(HWND hwnd, WPARAM wParam)
{
    if (!g_viewState.showConvertDialog) return false;
    if (wParam == VK_ESCAPE)
        CloseConvertDialog(hwnd);
    else if (wParam == VK_RETURN)
        DoConvertConfirmed(hwnd);
    return true;
}

static void OpenShortcuts(HWND hwnd)
{
    g_viewState.showShortcuts = true;
    g_viewState.dialogAlpha   = 0.0f;
    QueryPerformanceCounter(&g_dialogFadeLastTime);
    SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    ShowControls(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void CloseShortcuts(HWND hwnd)
{
    g_viewState.showShortcuts = false;
    InvalidateRect(hwnd, nullptr, FALSE);
}

static bool KeyDown_Shortcuts(HWND hwnd, WPARAM wParam)
{
    if (!g_viewState.showShortcuts) return false;
    if (wParam == VK_ESCAPE || wParam == VK_RETURN || wParam == VK_F1) CloseShortcuts(hwnd);
    return true;
}

static bool KeyDown_DeleteDlg(HWND hwnd, WPARAM wParam)
{
    if (IsLeaveDialogOpen())
    {
        if (wParam == VK_ESCAPE)      AnswerLeaveDlg(hwnd, 1);
        else if (wParam == VK_RETURN) AnswerLeaveDlg(hwnd, 2);
        return true;
    }
    if (!g_viewState.showDeleteConfirmDialog && !g_viewState.showUnsavedWarningDialog)
        return false;
    if (wParam == VK_ESCAPE)
    {
        g_viewState.showDeleteConfirmDialog  = false;
        g_viewState.showUnsavedWarningDialog = false;
        g_viewState.deleteDlgHoverBtn        = 0;
        g_viewState.deleteDlgPressedBtn      = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (wParam == VK_RETURN)
    {
        bool isWarning = g_viewState.showUnsavedWarningDialog;
        g_viewState.showDeleteConfirmDialog  = false;
        g_viewState.showUnsavedWarningDialog = false;
        g_viewState.deleteDlgHoverBtn        = 0;
        g_viewState.deleteDlgPressedBtn      = 0;
        if (!isWarning)
            DoDeleteConfirmed(hwnd);
        else
            InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static void ToggleFullScreen(HWND hwnd)
{
    auto& fs = g_fullScreen;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (!fs.active)
    {
        fs.placement.length = sizeof(fs.placement);
        MONITORINFO mi = { sizeof(mi) };
        if (!GetWindowPlacement(hwnd, &fs.placement)
            || !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
        fs.showStrip = g_viewState.showThumbStrip;
        fs.showPanel = g_viewState.showInfoPanel;
        fs.active    = true;
        g_viewState.showThumbStrip = g_viewState.showInfoPanel = false;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    else
    {
        fs.active = false;
        g_viewState.showThumbStrip = fs.showStrip;
        g_viewState.showInfoPanel  = fs.showPanel;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &fs.placement);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ShowControls(hwnd);
    }
    g_viewState.stripAnimHeight = g_viewState.showThumbStrip ? StripLayout::OpenH : 0.0f;
    g_viewState.panelAnimWidth  = g_viewState.showInfoPanel  ? PanelLayout::Width : 0.0f;
    ResetIndexIdleTimer(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static std::vector<uint8_t> MakeDib(const std::vector<uint8_t>& bgraPreMul, UINT w, UINT h)
{
    const size_t row = size_t(w) * 4;
    std::vector<uint8_t> dib(sizeof(BITMAPINFOHEADER) + row * h);
    auto* bi = reinterpret_cast<BITMAPINFOHEADER*>(dib.data());
    bi->biSize        = sizeof(*bi);
    bi->biWidth       = static_cast<LONG>(w);
    bi->biHeight      = static_cast<LONG>(h);
    bi->biPlanes      = 1;
    bi->biBitCount    = 32;
    bi->biCompression = BI_RGB;
    bi->biSizeImage   = static_cast<DWORD>(row * h);
    for (UINT y = 0; y < h; ++y)
    {
        const uint8_t* s = &bgraPreMul[row * (h - 1 - y)];
        uint8_t*       d = &dib[sizeof(*bi) + row * y];
        for (size_t i = 0; i < row; i += 4)
        {
            const int white = 255 - s[i + 3];
            for (int c = 0; c < 3; ++c) d[i + c] = static_cast<uint8_t>((std::min)(255, s[i + c] + white));
            d[i + 3] = 255;
        }
    }
    return dib;
}

static void CopyPhoto(HWND hwnd)
{
    if (g_edit.pixels.empty())
    {
        if (g_viewState.editIsAnimated) ShowToast(hwnd, L"Animations can't be copied", kToastHoldMs);
        return;
    }
    const auto dib = MakeDib(g_edit.pixels, g_edit.width, g_edit.height);
    bool ok = false;
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, dib.size()))
    {
        memcpy(GlobalLock(mem), dib.data(), dib.size());
        GlobalUnlock(mem);
        if (OpenClipboard(hwnd))
        {
            EmptyClipboard();
            ok = SetClipboardData(CF_DIB, mem) != nullptr;
            CloseClipboard();
        }
        if (!ok) GlobalFree(mem);
    }
    ShowToast(hwnd, ok ? L"Photo copied" : L"The photo could not be copied", kToastHoldMs, ok);
}

static void OpenPhotoDialog(HWND hwnd)
{
    std::wstring filter = L"Photos";
    filter.push_back(L'\0');
    filter += FolderNavigator::DialogPattern();
    filter.push_back(L'\0');

    std::wstring buf(32768, L'\0');
    const std::wstring dir = g_navigator ? g_navigator->directory() : std::wstring();
    OPENFILENAMEW ofn = {};
    ofn.lStructSize     = sizeof(ofn);
    ofn.hwndOwner       = hwnd;
    ofn.lpstrFile       = buf.data();
    ofn.nMaxFile        = static_cast<DWORD>(buf.size());
    ofn.lpstrFilter     = filter.c_str();
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.Flags           = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn)) OpenDropped(hwnd, { buf.c_str() });
}

static void ResetZoom(HWND hwnd)
{
    g_viewState.zoomTarget = 1.0f;
    g_viewState.panXTarget = 0.0f;
    g_viewState.panYTarget = 0.0f;
    StartZoomAnim(hwnd);
    ShowZoomIndicator(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void ZoomFromKeyboard(HWND hwnd, bool in)
{
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    ApplyZoom(hwnd, (rc.right - g_viewState.panelAnimWidth) * 0.5f, (rc.bottom - g_viewState.stripAnimHeight) * 0.5f,
              g_viewState.zoomTarget * (in ? 1.15f : 1.0f / 1.15f));
    ShowZoomIndicator(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Characters, not key codes: + and - sit on different keys in every keyboard layout
static LRESULT On_WM_CHAR(HWND hwnd, WPARAM ch)
{
    if (IsModalOpen()) return 0;
    if (ch == L'+' || ch == L'=') ZoomFromKeyboard(hwnd, true);
    else if (ch == L'-')          ZoomFromKeyboard(hwnd, false);
    else if (ch == L'0')          ResetZoom(hwnd);
    return 0;
}

static void CloseViewer(HWND hwnd)
{
    LeavePhoto(hwnd, [hwnd] {
        g_batchCancel.store(true);
        if (g_isSaving.load()) g_closeAfterSave = true;
        else                   DestroyWindow(hwnd);
    });
}

static LRESULT On_WM_KEYDOWN(HWND hwnd, WPARAM wParam)
{
    ResetIndexIdleTimer(hwnd);
    if (KeyDown_CropDialog(hwnd, wParam))    return 0;
    if (KeyDown_RotateFreeDlg(hwnd, wParam)) return 0;
    if (KeyDown_ResizeDlg(hwnd, wParam))     return 0;
    if (KeyDown_ConvertDlg(hwnd, wParam))    return 0;
    if (KeyDown_DeleteDlg(hwnd, wParam))     return 0;
    if (KeyDown_Shortcuts(hwnd, wParam))     return 0;

    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (wParam)
    {
    case VK_ESCAPE:
        if (g_batchRunning.load())
        {
            g_batchCancel.store(true);
            ShowToast(hwnd, L"Stopping…", 0);
        }
        else if (g_fullScreen.active) ToggleFullScreen(hwnd);
        else                     CloseViewer(hwnd);
        break;
    case VK_F11:
        ToggleFullScreen(hwnd);
        break;
    case 'C':
        if (ctrl) CopyPhoto(hwnd);
        break;
    case 'O':
        if (ctrl) OpenPhotoDialog(hwnd);
        break;
    case 'W':
        if (GetKeyState(VK_CONTROL) & 0x8000)
            CloseViewer(hwnd);
        break;
    case 'I':
        g_viewState.showInfoPanel = !g_viewState.showInfoPanel;
        SaveSettings();
        StartPanelAnim(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case 'T':
        g_viewState.use12HourTime = !g_viewState.use12HourTime;
        SaveSettings();
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case 'F':
        g_viewState.showThumbStrip = !g_viewState.showThumbStrip;
        SaveSettings();
        StartStripAnim(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case VK_LEFT:
        if (GetKeyState(VK_CONTROL) & 0x8000)
            DoRotateCCW(hwnd);
        else if (g_navigator && !g_navigator->empty())
            LeavePhoto(hwnd, [hwnd] { NavigateTo(hwnd, g_navigator->prev()); });
        break;
    case VK_RIGHT:
        if (GetKeyState(VK_CONTROL) & 0x8000)
            DoRotateCW(hwnd);
        else if (g_navigator && !g_navigator->empty())
            LeavePhoto(hwnd, [hwnd] { NavigateTo(hwnd, g_navigator->next()); });
        break;
    case VK_OEM_4:
        DoRotateCCW(hwnd);
        break;
    case VK_OEM_6:
        DoRotateCW(hwnd);
        break;
    case VK_DELETE:
        DoDelete(hwnd);
        break;
    case 'S':
        if ((GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000))
            DoOpenConvertDialog(hwnd);
        else if (ctrl)
        {
            if (g_edit.isDirty) DoSave(hwnd);
            else if (!g_edit.pixels.empty()) ShowToast(hwnd, L"No changes to save", kToastHoldMs);
        }
        break;
    case VK_F1:
        OpenShortcuts(hwnd);
        break;
    }
    return 0;
}

// ─── WM_LBUTTONDOWN sub-handlers ─────────────────────────────────────────────

static bool LBDown_CropDialog(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showCropDialog) return false;
    if (g_renderer && g_renderer->IsCropDlgVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        for (int i = 0; i < 5; ++i)
            if (inR(mx, my, g_renderer->GetCropDlgRatioRect(i)))
            {
                g_viewState.cropDlgPressedBtn = i + 1;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        if (inR(mx, my, g_renderer->GetCropDlgCancelRect()))
        {
            g_viewState.cropDlgPressedBtn = 6;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (inR(mx, my, g_renderer->GetCropDlgApplyRect()))
        {
            g_viewState.cropDlgPressedBtn = 7;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        D2D1_RECT_F imgR = g_renderer->GetImageDisplayRect();
        float imgW = imgR.right - imgR.left;
        float imgH = imgR.bottom - imgR.top;
        if (imgW > 0.0f && imgH > 0.0f)
        {
            float cx0 = imgR.left + g_viewState.cropX0 * imgW;
            float cy0 = imgR.top  + g_viewState.cropY0 * imgH;
            float cx1 = imgR.left + g_viewState.cropX1 * imgW;
            float cy1 = imgR.top  + g_viewState.cropY1 * imgH;
            float midX = (cx0 + cx1) * 0.5f;
            float midY = (cy0 + cy1) * 0.5f;
            constexpr float kHitR = 12.0f;
            auto hitHandle = [&](float hx, float hy) {
                return fabsf(mx - hx) <= kHitR && fabsf(my - hy) <= kHitR;
            };
            int handle = 0;
            if      (hitHandle(cx0, cy0))  handle = 1;
            else if (hitHandle(cx1, cy0))  handle = 2;
            else if (hitHandle(cx0, cy1))  handle = 3;
            else if (hitHandle(cx1, cy1))  handle = 4;
            else if (hitHandle(midX, cy0)) handle = 5;
            else if (hitHandle(midX, cy1)) handle = 6;
            else if (hitHandle(cx0, midY)) handle = 7;
            else if (hitHandle(cx1, midY)) handle = 8;
            else if (mx > cx0 && mx < cx1 && my > cy0 && my < cy1) handle = 9;
            if (handle != 0)
            {
                g_cropDragging      = true;
                g_cropDragHandle    = handle;
                g_cropDragAnchorX   = mx;
                g_cropDragAnchorY   = my;
                g_cropDragSavedX0   = g_viewState.cropX0;
                g_cropDragSavedY0   = g_viewState.cropY0;
                g_cropDragSavedX1   = g_viewState.cropX1;
                g_cropDragSavedY1   = g_viewState.cropY1;
                SetCapture(hwnd);
                return true;
            }
        }
    }
    return true;
}

static bool LBDown_RotateFreeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showRotateFreeDialog) return false;
    if (g_renderer && g_renderer->IsRotFreeDlgVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        if (inR(mx, my, g_renderer->GetRotFreeDlgSliderRect()))
        {
            g_rotFreeDlgSliderDragging = true;
            SetCapture(hwnd);
            D2D1_RECT_F sr = g_renderer->GetRotFreeDlgSliderRect();
            float railLeft  = sr.left  + 9.0f;
            float railRight = sr.right  - 9.0f;
            float t = (mx - railLeft) / (railRight - railLeft);
            float angle = t * 90.0f - 45.0f;
            if (angle < -45.0f) angle = -45.0f;
            if (angle >  45.0f) angle =  45.0f;
            g_viewState.rotateFreeAngle = angle;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        else
        {
            int hit = 0;
            if      (inR(mx, my, g_renderer->GetRotFreeDlgCoarseDecRect())) hit = 1;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgFineDecRect()))   hit = 2;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgFineIncRect()))   hit = 3;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgCoarseIncRect())) hit = 4;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgResetRect()))     hit = 5;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgCancelRect()))    hit = 6;
            else if (inR(mx, my, g_renderer->GetRotFreeDlgApplyRect()))     hit = 7;
            g_viewState.rotateFreeDlgPressBtn = hit;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return true;
}

static bool LBDown_ResizeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showResizeDialog) return false;
    if (g_renderer && g_renderer->IsResizeDialogVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int hit = 0;
        if      (inR(mx, my, g_renderer->GetResizeDlgCancelRect()))  hit = 1;
        else if (inR(mx, my, g_renderer->GetResizeDlgApplyRect()))   hit = 2;
        else if (inR(mx, my, g_renderer->GetResizeDlgModePxRect()))  hit = 3;
        else if (inR(mx, my, g_renderer->GetResizeDlgModePctRect())) hit = 4;
        else if (inR(mx, my, g_renderer->GetResizeDlgWDecRect()))    hit = 5;
        else if (inR(mx, my, g_renderer->GetResizeDlgWIncRect()))    hit = 6;
        else if (inR(mx, my, g_renderer->GetResizeDlgHDecRect()))    hit = 7;
        else if (inR(mx, my, g_renderer->GetResizeDlgHIncRect()))    hit = 8;
        else if (inR(mx, my, g_renderer->GetResizeDlgLockRect()))    hit = 9;
        g_viewState.resizeDlgPressedBtn = hit;
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static int HitTestConvertDlg(float mx, float my)
{
    if (!g_renderer || !g_renderer->IsConvertDialogVisible()) return 0;
    auto inR = [](float x, float y, const D2D1_RECT_F& r) {
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    };
    if (inR(mx, my, g_renderer->GetConvertDlgCancelRect()))   return 1;
    if (inR(mx, my, g_renderer->GetConvertDlgApplyRect()))    return 2;
    if (inR(mx, my, g_renderer->GetConvertDlgDecRect()))      return 3;
    if (inR(mx, my, g_renderer->GetConvertDlgIncRect()))      return 4;
    if (inR(mx, my, g_renderer->GetConvertDlgLosslessRect())) return 5;
    if (inR(mx, my, g_renderer->GetConvertDlgBgRect()))       return 6;
    if (inR(mx, my, g_renderer->GetConvertDlgFolderRect()))   return 7;
    for (int i = 0; i < kConvertFormatCount; ++i)
        if (inR(mx, my, g_renderer->GetConvertDlgFormatRect(i))) return 10 + i;
    for (int i = 0; i < kConvertSizeCount; ++i)
        if (inR(mx, my, g_renderer->GetConvertDlgSizeRect(i))) return 20 + i;
    return 0;
}

static bool LBDown_ConvertDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showConvertDialog) return false;
    g_viewState.convertDlgPressedBtn = HitTestConvertDlg(mx, my);
    SetCapture(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

static bool LBDown_DeleteDlg(HWND hwnd, float mx, float my)
{
    if (IsLeaveDialogOpen())
    {
        g_viewState.deleteDlgPressedBtn = HitTestLeaveDlg(mx, my);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (!g_viewState.showDeleteConfirmDialog && !g_viewState.showUnsavedWarningDialog)
        return false;
    if (g_renderer && g_renderer->IsDeleteDialogVisible())
    {
        auto inRect = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        if (!g_viewState.showUnsavedWarningDialog &&
            inRect(mx, my, g_renderer->GetDlgCancelRect()))
            g_viewState.deleteDlgPressedBtn = 1;
        else if (inRect(mx, my, g_renderer->GetDlgDeleteRect()))
            g_viewState.deleteDlgPressedBtn = 2;
        else
            g_viewState.deleteDlgPressedBtn = 0;
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static void LBDown_MainArea(HWND hwnd, float mx, float my)
{
    g_mouseDownX = mx;
    g_mouseDownY = my;
    SetCapture(hwnd);
    ResetIndexIdleTimer(hwnd);

    g_clickIsInfoButton = HitTestInfoButton(hwnd, mx, my, g_viewState.panelAnimWidth);
    g_clickIsDeleteBtn  = false;
    if (!g_clickIsInfoButton && g_renderer && g_renderer->IsDeleteBtnVisible())
    {
        D2D1_RECT_F dr = g_renderer->GetDeleteBtnRect();
        g_clickIsDeleteBtn = (mx >= dr.left && mx <= dr.right && my >= dr.top && my <= dr.bottom);
    }
    if (g_clickIsInfoButton)
    {
        g_viewState.infoBtnPressed = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (g_clickIsDeleteBtn)
    {
        g_viewState.deleteBtnPressed = true;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (g_clickIsInfoButton || g_clickIsDeleteBtn) return;

    if (g_renderer && g_renderer->IsEditToolbarVisible() && !g_viewState.editIsAnimated)
    {
        auto inR2 = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        D2D1_RECT_F rL    = g_renderer->GetEditBtnRotLRect();
        D2D1_RECT_F rR    = g_renderer->GetEditBtnRotRRect();
        D2D1_RECT_F rMore = g_renderer->GetEditBtnMoreRect();
        D2D1_RECT_F rFr   = g_renderer->GetEditBtnRotFreeRect();
        D2D1_RECT_F rRz   = g_renderer->GetEditBtnResizeRect();
        D2D1_RECT_F rCr   = g_renderer->GetEditBtnCropRect();
        D2D1_RECT_F rCv   = g_renderer->GetEditBtnConvertRect();
        bool hitL    = inR2(mx, my, rL);
        bool hitR    = inR2(mx, my, rR);
        bool hitMore = inR2(mx, my, rMore);
        bool hitFr   = inR2(mx, my, rFr);
        bool hitRz   = inR2(mx, my, rRz);
        bool hitCr   = inR2(mx, my, rCr);
        bool hitCv   = inR2(mx, my, rCv);
        if (hitL || hitR || hitMore || hitFr || hitRz || hitCr || hitCv)
        {
            g_clickInToolbar = true;
            g_viewState.editBtnRotLPressed    = hitL;
            g_viewState.editBtnRotRPressed    = hitR;
            g_viewState.editBtnMorePressed    = hitMore;
            g_viewState.editBtnRotFreePressed = hitFr;
            g_viewState.editBtnResizePressed  = hitRz;
            g_viewState.editBtnCropPressed    = hitCr;
            g_viewState.editBtnConvertPressed = hitCv;
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }

    if (g_renderer && g_renderer->IsSaveBarVisible() && g_viewState.editDirty)
    {
        D2D1_RECT_F rSave    = g_renderer->GetSaveBarSaveRect();
        D2D1_RECT_F rDiscard = g_renderer->GetSaveBarDiscardRect();
        D2D1_RECT_F rSaveAs  = g_renderer->GetSaveBarSaveAsRect();
        bool hitSave    = (mx >= rSave.left    && mx <= rSave.right    && my >= rSave.top    && my <= rSave.bottom);
        bool hitDiscard = (mx >= rDiscard.left && mx <= rDiscard.right && my >= rDiscard.top && my <= rDiscard.bottom);
        bool hitSaveAs  = (mx >= rSaveAs.left  && mx <= rSaveAs.right  && my >= rSaveAs.top  && my <= rSaveAs.bottom);
        if (hitSave || hitDiscard || hitSaveAs)
        {
            g_clickInSaveBar = true;
            g_viewState.saveBarPressedBtn = hitSave ? 1 : (hitDiscard ? 2 : 3);
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }

    if (g_renderer && g_renderer->IsStripToggleVisible())
    {
        D2D1_RECT_F tr = g_renderer->GetStripToggleRect();
        if (mx >= tr.left && mx <= tr.right && my >= tr.top && my <= tr.bottom)
        {
            g_viewState.toggleBtnPressed = true;
            g_clickInStrip = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }

    if (g_viewState.stripAnimHeight > 0.0f)
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        // Info panel is drawn over the strip; clicks under the panel must reach the panel
        if (my >= static_cast<float>(rc.bottom) - g_viewState.stripAnimHeight
            && mx < static_cast<float>(rc.right) - g_viewState.panelAnimWidth)
        {
            g_clickInStrip = true;
            return;
        }
    }

    if (g_viewState.panelAnimWidth > 0.0f)
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (mx >= static_cast<float>(rc.right) - g_viewState.panelAnimWidth)
        {
            if (g_renderer && g_renderer->IsLocationConsentVisible())
            {
                auto inR = [](float x, float y, const D2D1_RECT_F& r) {
                    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
                };
                if      (inR(mx, my, g_renderer->GetLocationYesRect())) g_viewState.locationConsentPress = 1;
                else if (inR(mx, my, g_renderer->GetLocationNoRect()))  g_viewState.locationConsentPress = 2;
                if (g_viewState.locationConsentPress != 0)
                    InvalidateRect(hwnd, nullptr, FALSE);
            }
            g_clickInPanel = true;
            return;
        }
    }

    ArrowZone zone = (g_viewState.imageTotal > 0)
                     ? HitTestArrow(hwnd, mx, my, g_viewState.panelAnimWidth)
                     : ArrowZone::None;
    g_mouseInArrowZone = (zone != ArrowZone::None);
    g_clickIsLeft      = (zone == ArrowZone::Left);
    g_viewState.leftArrowPressed  = (zone == ArrowZone::Left);
    g_viewState.rightArrowPressed = (zone == ArrowZone::Right);
    if (g_viewState.leftArrowPressed || g_viewState.rightArrowPressed)
        InvalidateRect(hwnd, nullptr, FALSE);

    g_dragging        = true;
    g_dragStartX      = mx;
    g_dragStartY      = my;
    g_panAtDragStartX = g_viewState.panX;
    g_panAtDragStartY = g_viewState.panY;
}

static LRESULT On_WM_LBUTTONDOWN(HWND hwnd, LPARAM lParam)
{
    float mx = static_cast<float>(GET_X_LPARAM(lParam));
    float my = static_cast<float>(GET_Y_LPARAM(lParam));
    if (LBDown_CropDialog(hwnd, mx, my))    return 0;
    if (LBDown_RotateFreeDlg(hwnd, mx, my)) return 0;
    if (LBDown_ResizeDlg(hwnd, mx, my))     return 0;
    if (LBDown_ConvertDlg(hwnd, mx, my))    return 0;
    if (LBDown_DeleteDlg(hwnd, mx, my))     return 0;
    if (g_viewState.showShortcuts)          return 0;
    LBDown_MainArea(hwnd, mx, my);
    return 0;
}

// ─── WM_MOUSEMOVE sub-handlers ───────────────────────────────────────────────

static bool MouseMove_CropDialog(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showCropDialog) return false;
    if (g_cropDragging && g_renderer)
    {
        D2D1_RECT_F imgR = g_renderer->GetImageDisplayRect();
        float imgW = imgR.right - imgR.left;
        float imgH = imgR.bottom - imgR.top;
        if (imgW > 0.0f && imgH > 0.0f)
        {
            float ndx = (mx - g_cropDragAnchorX) / imgW;
            float ndy = (my - g_cropDragAnchorY) / imgH;
            constexpr float kMinSize = 0.03f;
            float x0 = g_cropDragSavedX0, y0 = g_cropDragSavedY0;
            float x1 = g_cropDragSavedX1, y1 = g_cropDragSavedY1;
            switch (g_cropDragHandle) {
            case 1: x0 = x0 + ndx; y0 = y0 + ndy; break;
            case 2: x1 = x1 + ndx; y0 = y0 + ndy; break;
            case 3: x0 = x0 + ndx; y1 = y1 + ndy; break;
            case 4: x1 = x1 + ndx; y1 = y1 + ndy; break;
            case 5: y0 = y0 + ndy; break;
            case 6: y1 = y1 + ndy; break;
            case 7: x0 = x0 + ndx; break;
            case 8: x1 = x1 + ndx; break;
            case 9:
            {
                float w = x1 - x0, h = y1 - y0;
                x0 = x0 + ndx; x1 = x0 + w;
                y0 = y0 + ndy; y1 = y0 + h;
                if (x0 < 0.0f) { x0 = 0.0f; x1 = w; }
                if (x1 > 1.0f) { x1 = 1.0f; x0 = 1.0f - w; }
                if (y0 < 0.0f) { y0 = 0.0f; y1 = h; }
                if (y1 > 1.0f) { y1 = 1.0f; y0 = 1.0f - h; }
                break;
            }
            }
            if (g_cropDragHandle != 9)
            {
                x0 = max(0.0f, min(x0, 1.0f));
                y0 = max(0.0f, min(y0, 1.0f));
                x1 = max(0.0f, min(x1, 1.0f));
                y1 = max(0.0f, min(y1, 1.0f));
                if (x1 < x0 + kMinSize) {
                    if (g_cropDragHandle == 1 || g_cropDragHandle == 3 || g_cropDragHandle == 7)
                        x0 = x1 - kMinSize;
                    else
                        x1 = x0 + kMinSize;
                }
                if (y1 < y0 + kMinSize) {
                    if (g_cropDragHandle == 1 || g_cropDragHandle == 2 || g_cropDragHandle == 5)
                        y0 = y1 - kMinSize;
                    else
                        y1 = y0 + kMinSize;
                }
            }
            g_viewState.cropX0 = x0; g_viewState.cropY0 = y0;
            g_viewState.cropX1 = x1; g_viewState.cropY1 = y1;
            if (g_viewState.cropAspectMode != 0)
                ApplyCropAspectConstraintDrag(imgW, imgH, g_cropDragHandle);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else if (g_renderer && g_renderer->IsCropDlgVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        for (int i = 0; i < 5; ++i)
            if (inR(mx, my, g_renderer->GetCropDlgRatioRect(i))) { newHover = i + 1; break; }
        if (!newHover && inR(mx, my, g_renderer->GetCropDlgCancelRect())) newHover = 6;
        if (!newHover && inR(mx, my, g_renderer->GetCropDlgApplyRect()))  newHover = 7;
        if (newHover != g_viewState.cropDlgHoverBtn)
        {
            g_viewState.cropDlgHoverBtn = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return true;
}

static bool MouseMove_RotateFreeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showRotateFreeDialog) return false;
    if (g_rotFreeDlgSliderDragging && g_renderer && g_renderer->IsRotFreeDlgVisible())
    {
        D2D1_RECT_F sr = g_renderer->GetRotFreeDlgSliderRect();
        float railLeft  = sr.left  + 9.0f;
        float railRight = sr.right  - 9.0f;
        float t = (mx - railLeft) / (railRight - railLeft);
        float angle = t * 90.0f - 45.0f;
        if (angle < -45.0f) angle = -45.0f;
        if (angle >  45.0f) angle =  45.0f;
        if (fabsf(angle - g_viewState.rotateFreeAngle) > 0.05f)
        {
            g_viewState.rotateFreeAngle = angle;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else if (g_renderer && g_renderer->IsRotFreeDlgVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        if      (inR(mx, my, g_renderer->GetRotFreeDlgCoarseDecRect())) newHover = 1;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgFineDecRect()))   newHover = 2;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgFineIncRect()))   newHover = 3;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgCoarseIncRect())) newHover = 4;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgResetRect()))     newHover = 5;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgCancelRect()))    newHover = 6;
        else if (inR(mx, my, g_renderer->GetRotFreeDlgApplyRect()))     newHover = 7;
        if (newHover != g_viewState.rotateFreeDlgHoverBtn)
        {
            g_viewState.rotateFreeDlgHoverBtn = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return true;
}

static bool MouseMove_ResizeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showResizeDialog) return false;
    if (g_renderer && g_renderer->IsResizeDialogVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        if      (inR(mx, my, g_renderer->GetResizeDlgCancelRect()))  newHover = 1;
        else if (inR(mx, my, g_renderer->GetResizeDlgApplyRect()))   newHover = 2;
        else if (inR(mx, my, g_renderer->GetResizeDlgModePxRect()))  newHover = 3;
        else if (inR(mx, my, g_renderer->GetResizeDlgModePctRect())) newHover = 4;
        else if (inR(mx, my, g_renderer->GetResizeDlgWDecRect()))    newHover = 5;
        else if (inR(mx, my, g_renderer->GetResizeDlgWIncRect()))    newHover = 6;
        else if (inR(mx, my, g_renderer->GetResizeDlgHDecRect()))    newHover = 7;
        else if (inR(mx, my, g_renderer->GetResizeDlgHIncRect()))    newHover = 8;
        else if (inR(mx, my, g_renderer->GetResizeDlgLockRect()))    newHover = 9;
        if (newHover != g_viewState.resizeDlgHoverBtn)
        {
            g_viewState.resizeDlgHoverBtn = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return true;
}

static bool MouseMove_ConvertDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showConvertDialog) return false;
    const int newHover = HitTestConvertDlg(mx, my);
    if (newHover != g_viewState.convertDlgHoverBtn)
    {
        g_viewState.convertDlgHoverBtn = newHover;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static bool MouseMove_DeleteDlg(HWND hwnd, float mx, float my)
{
    if (IsLeaveDialogOpen())
    {
        const int hover = HitTestLeaveDlg(mx, my);
        if (hover != g_viewState.deleteDlgHoverBtn) InvalidateRect(hwnd, nullptr, FALSE);
        g_viewState.deleteDlgHoverBtn = hover;
        return true;
    }
    if (!g_viewState.showDeleteConfirmDialog && !g_viewState.showUnsavedWarningDialog)
        return false;
    if (g_renderer && g_renderer->IsDeleteDialogVisible())
    {
        auto inRect = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        if (!g_viewState.showUnsavedWarningDialog &&
            inRect(mx, my, g_renderer->GetDlgCancelRect()))
            newHover = 1;
        else if (inRect(mx, my, g_renderer->GetDlgDeleteRect()))
            newHover = 2;
        if (newHover != g_viewState.deleteDlgHoverBtn)
        {
            g_viewState.deleteDlgHoverBtn = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return true;
}

static void MouseMove_Idle(HWND hwnd, float mx, float my)
{
    if (!g_viewState.editIsAnimated && !g_edit.pixels.empty())
    {
        if (!g_mouseTracking)
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            g_mouseTracking = true;
        }
        if (!g_viewState.editDirty)
        {
            KillTimer(hwnd, kEditToolbarFadeTimerID);
            KillTimer(hwnd, kEditToolbarIdleTimerID);
            SetTimer(hwnd, kEditToolbarIdleTimerID, 2000, nullptr);
        }
        if (g_viewState.editToolbarAlpha < 1.0f)
        {
            g_viewState.editToolbarAlpha = 1.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    if (g_renderer && g_renderer->IsEditToolbarVisible()
        && !g_viewState.showCropDialog && !g_viewState.showResizeDialog && !g_viewState.showRotateFreeDialog
        && !g_viewState.showConvertDialog)
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHov = 0;
        if      (inR(mx, my, g_renderer->GetEditBtnConvertRect())) newHov = 7;
        else if (inR(mx, my, g_renderer->GetEditBtnRotLRect()))    newHov = 1;
        else if (inR(mx, my, g_renderer->GetEditBtnRotRRect()))    newHov = 2;
        else if (inR(mx, my, g_renderer->GetEditBtnMoreRect()))    newHov = 3;
        else if (inR(mx, my, g_renderer->GetEditBtnRotFreeRect())) newHov = 4;
        else if (inR(mx, my, g_renderer->GetEditBtnResizeRect()))  newHov = 5;
        else if (inR(mx, my, g_renderer->GetEditBtnCropRect()))    newHov = 6;
        if (newHov != g_viewState.editToolbarHoverBtn)
        {
            g_viewState.editToolbarHoverBtn    = newHov;
            g_viewState.editToolbarTooltipAlpha = 0.0f;
            KillTimer(hwnd, kTooltipFadeTimerID);
            if (newHov != 0)
                SetTimer(hwnd, kTooltipDelayTimerID, 500, nullptr);
            else
                KillTimer(hwnd, kTooltipDelayTimerID);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else if (g_viewState.editToolbarHoverBtn != 0)
    {
        g_viewState.editToolbarHoverBtn    = 0;
        g_viewState.editToolbarTooltipAlpha = 0.0f;
        KillTimer(hwnd, kTooltipDelayTimerID);
        KillTimer(hwnd, kTooltipFadeTimerID);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    if (g_renderer && g_renderer->IsLocationConsentVisible())
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        if      (inR(mx, my, g_renderer->GetLocationYesRect())) newHover = 1;
        else if (inR(mx, my, g_renderer->GetLocationNoRect()))  newHover = 2;
        if (newHover != g_viewState.locationConsentHover)
        {
            g_viewState.locationConsentHover = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else if (g_viewState.locationConsentHover != 0)
    {
        g_viewState.locationConsentHover = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    if (g_renderer && g_renderer->IsSaveBarVisible())
    {
        if (!g_mouseTracking)
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            g_mouseTracking = true;
        }
        auto inRect = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        int newHover = 0;
        if      (inRect(mx, my, g_renderer->GetSaveBarSaveRect()))    newHover = 1;
        else if (inRect(mx, my, g_renderer->GetSaveBarDiscardRect())) newHover = 2;
        else if (inRect(mx, my, g_renderer->GetSaveBarSaveAsRect()))  newHover = 3;
        if (newHover != g_viewState.saveBarHover)
        {
            g_viewState.saveBarHover = newHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else if (g_viewState.saveBarHover != 0)
    {
        g_viewState.saveBarHover = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    {
        bool overInfo = false;
        if (g_renderer && g_renderer->IsMapPreviewVisible() && g_imageInfo.hasGpsDecimal)
        {
            const D2D1_RECT_F r = g_renderer->GetMapInfoRect();
            overInfo = mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom;
        }
        if (overInfo != g_viewState.mapAttribHover)
        {
            g_viewState.mapAttribHover = overInfo;
            if (overInfo)
            {
                if (!g_mouseTracking)
                {
                    TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    g_mouseTracking = true;
                }
                if (!g_viewState.mapAttribOpen)
                    SetTimer(hwnd, kMapAttribTimerID, 400, nullptr);
            }
            else
            {
                KillTimer(hwnd, kMapAttribTimerID);
                g_viewState.mapAttribOpen = false;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    if (!g_dragging) return;
    float nx = g_panAtDragStartX + (mx - g_dragStartX);
    float ny = g_panAtDragStartY + (my - g_dragStartY);
    g_viewState.panX = g_viewState.panXTarget = nx;
    g_viewState.panY = g_viewState.panYTarget = ny;
    InvalidateRect(hwnd, nullptr, FALSE);
}

static LRESULT On_WM_MOUSEMOVE(HWND hwnd, LPARAM lParam)
{
    float mx = static_cast<float>(GET_X_LPARAM(lParam));
    float my = static_cast<float>(GET_Y_LPARAM(lParam));
    // Windows also sends this when only the window under a resting mouse changed
    static LPARAM lastPos = -1;
    if (lParam != lastPos)
    {
        lastPos = lParam;
        ShowControls(hwnd);
        if (g_fullScreen.active) ResetIndexIdleTimer(hwnd);
    }
    if (MouseMove_CropDialog(hwnd, mx, my))    return 0;
    if (MouseMove_RotateFreeDlg(hwnd, mx, my)) return 0;
    if (MouseMove_ResizeDlg(hwnd, mx, my))     return 0;
    if (MouseMove_ConvertDlg(hwnd, mx, my))    return 0;
    if (MouseMove_DeleteDlg(hwnd, mx, my))     return 0;
    if (g_viewState.showShortcuts)             return 0;
    MouseMove_Idle(hwnd, mx, my);
    return 0;
}

// ─── WM_LBUTTONUP sub-handlers ───────────────────────────────────────────────

static LRESULT LBUp_CropDialog(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showCropDialog) return -1;
    if (g_cropDragging)
    {
        g_cropDragging = false;
        g_cropDragHandle = 0;
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    int pressed = g_viewState.cropDlgPressedBtn;
    g_viewState.cropDlgPressedBtn = 0;
    ReleaseCapture();
    if (g_renderer && g_renderer->IsCropDlgVisible() && pressed != 0)
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        if (pressed >= 1 && pressed <= 5)
        {
            if (inR(mx, my, g_renderer->GetCropDlgRatioRect(pressed - 1)))
            {
                g_viewState.cropAspectMode = pressed - 1;
                if (g_viewState.cropAspectMode != 0)
                {
                    D2D1_RECT_F imgR = g_renderer->GetImageDisplayRect();
                    float imgW = imgR.right - imgR.left;
                    float imgH = imgR.bottom - imgR.top;
                    if (imgW > 0.0f && imgH > 0.0f)
                        ApplyCropAspectConstraint(imgW, imgH);
                }
            }
        }
        else if (pressed == 6)
        {
            if (inR(mx, my, g_renderer->GetCropDlgCancelRect()))
            {
                g_viewState.showCropDialog    = false;
                g_viewState.cropDlgHoverBtn   = 0;
                g_viewState.cropDlgPressedBtn = 0;
            }
        }
        else if (pressed == 7)
        {
            if (inR(mx, my, g_renderer->GetCropDlgApplyRect()))
                DoApplyCrop(hwnd);
        }
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_RotateFreeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showRotateFreeDialog) return -1;
    if (g_rotFreeDlgSliderDragging)
    {
        g_rotFreeDlgSliderDragging = false;
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    int pressed = g_viewState.rotateFreeDlgPressBtn;
    g_viewState.rotateFreeDlgPressBtn = 0;
    ReleaseCapture();
    if (g_renderer && g_renderer->IsRotFreeDlgVisible() && pressed != 0)
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        auto clampAngle = [](float a) {
            return a < -45.0f ? -45.0f : (a > 45.0f ? 45.0f : a);
        };
        switch (pressed)
        {
        case 1:
            if (inR(mx, my, g_renderer->GetRotFreeDlgCoarseDecRect()))
                g_viewState.rotateFreeAngle = clampAngle(g_viewState.rotateFreeAngle - 1.0f);
            break;
        case 2:
            if (inR(mx, my, g_renderer->GetRotFreeDlgFineDecRect()))
                g_viewState.rotateFreeAngle = clampAngle(g_viewState.rotateFreeAngle - 0.1f);
            break;
        case 3:
            if (inR(mx, my, g_renderer->GetRotFreeDlgFineIncRect()))
                g_viewState.rotateFreeAngle = clampAngle(g_viewState.rotateFreeAngle + 0.1f);
            break;
        case 4:
            if (inR(mx, my, g_renderer->GetRotFreeDlgCoarseIncRect()))
                g_viewState.rotateFreeAngle = clampAngle(g_viewState.rotateFreeAngle + 1.0f);
            break;
        case 5:
            if (inR(mx, my, g_renderer->GetRotFreeDlgResetRect()))
                g_viewState.rotateFreeAngle = 0.0f;
            break;
        case 6:
            g_viewState.showRotateFreeDialog  = false;
            g_viewState.rotateFreeDlgHoverBtn = 0;
            break;
        case 7:
            if (inR(mx, my, g_renderer->GetRotFreeDlgApplyRect()))
                DoApplyRotateFree(hwnd);
            break;
        }
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_ResizeDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showResizeDialog) return -1;
    int pressed = g_viewState.resizeDlgPressedBtn;
    g_viewState.resizeDlgPressedBtn = 0;
    ReleaseCapture();
    if (g_renderer && g_renderer->IsResizeDialogVisible() && pressed != 0)
    {
        auto inR = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        switch (pressed)
        {
        case 1:
            g_viewState.showResizeDialog  = false;
            g_viewState.resizeDlgHoverBtn = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case 2:
            if (inR(mx, my, g_renderer->GetResizeDlgApplyRect()))
                DoResizeConfirmed(hwnd);
            else
                InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case 3:
            if (inR(mx, my, g_renderer->GetResizeDlgModePxRect()) && g_viewState.resizeMode != 0)
            {
                g_viewState.resizeMode = 0;
                g_viewState.resizeW = g_viewState.resizeOrigW;
                g_viewState.resizeH = g_viewState.resizeOrigH;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case 4:
            if (inR(mx, my, g_renderer->GetResizeDlgModePctRect()) && g_viewState.resizeMode != 1)
            {
                g_viewState.resizeMode = 1;
                g_viewState.resizePct  = 100;
                g_viewState.resizeW    = g_viewState.resizeOrigW;
                g_viewState.resizeH    = g_viewState.resizeOrigH;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case 9:
            if (inR(mx, my, g_renderer->GetResizeDlgLockRect()))
            {
                g_viewState.resizeLockAspect = !g_viewState.resizeLockAspect;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        default:
        {
            bool stillOn = false;
            if      (pressed == 5 && inR(mx, my, g_renderer->GetResizeDlgWDecRect())) stillOn = true;
            else if (pressed == 6 && inR(mx, my, g_renderer->GetResizeDlgWIncRect())) stillOn = true;
            else if (pressed == 7 && inR(mx, my, g_renderer->GetResizeDlgHDecRect())) stillOn = true;
            else if (pressed == 8 && inR(mx, my, g_renderer->GetResizeDlgHIncRect())) stillOn = true;
            if (stillOn) ResizeDlgAdjust(hwnd, pressed);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        }
    }
    else
        InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_ConvertDlg(HWND hwnd, float mx, float my)
{
    if (!g_viewState.showConvertDialog) return -1;
    const int pressed = g_viewState.convertDlgPressedBtn;
    g_viewState.convertDlgPressedBtn = 0;
    ReleaseCapture();
    if (pressed != 0 && HitTestConvertDlg(mx, my) == pressed)
    {
        if (pressed == 1)
        {
            CloseConvertDialog(hwnd);
            return 0;
        }
        if (pressed == 2)
        {
            DoConvertConfirmed(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (pressed == 3 || pressed == 4)      ConvertDlgAdjust(pressed);
        else if (pressed == 5)
        {
            bool& lossless = CanRepackJpeg(g_viewState) ? g_viewState.convertLosslessJpeg : g_viewState.convertLossless;
            lossless = !lossless;
        }
        else if (pressed == 6)                 g_viewState.convertFlattenBlack = !g_viewState.convertFlattenBlack;
        else if (pressed == 7)                 g_viewState.convertWholeFolder = !g_viewState.convertWholeFolder;
        else if (pressed >= 10 && pressed < 10 + kConvertFormatCount)
        {
            SelectConvertFormat(pressed - 10);
        }
        else if (pressed >= 20 && pressed < 20 + kConvertSizeCount)
        {
            g_viewState.convertSize = pressed - 20;
        }
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_DeleteDlg(HWND hwnd, float mx, float my)
{
    if (IsLeaveDialogOpen())
    {
        const int button = g_viewState.deleteDlgPressedBtn;
        g_viewState.deleteDlgPressedBtn = 0;
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        if (button && HitTestLeaveDlg(mx, my) == button) AnswerLeaveDlg(hwnd, button);
        return 0;
    }
    if (!g_viewState.showDeleteConfirmDialog && !g_viewState.showUnsavedWarningDialog)
        return -1;
    int pressed = g_viewState.deleteDlgPressedBtn;
    g_viewState.deleteDlgPressedBtn = 0;
    ReleaseCapture();
    if (g_renderer && g_renderer->IsDeleteDialogVisible() && pressed != 0)
    {
        auto inRect = [](float x, float y, const D2D1_RECT_F& r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        bool hitCancel = !g_viewState.showUnsavedWarningDialog &&
                          inRect(mx, my, g_renderer->GetDlgCancelRect());
        bool hitDelete = inRect(mx, my, g_renderer->GetDlgDeleteRect());
        if (g_viewState.showUnsavedWarningDialog)
        {
            if (hitDelete)
            {
                g_viewState.showUnsavedWarningDialog = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        else
        {
            if (hitCancel && pressed == 1)
            {
                g_viewState.showDeleteConfirmDialog = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            else if (hitDelete && pressed == 2)
            {
                g_viewState.showDeleteConfirmDialog = false;
                g_viewState.deleteDlgHoverBtn = 0;
                DoDeleteConfirmed(hwnd);
            }
            else
                InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    else
        InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_EditToolbar(HWND hwnd, float mx, float my)
{
    if (!g_clickInToolbar) return -1;
    bool wasL    = g_viewState.editBtnRotLPressed;
    bool wasR    = g_viewState.editBtnRotRPressed;
    bool wasMore = g_viewState.editBtnMorePressed;
    bool wasFr   = g_viewState.editBtnRotFreePressed;
    bool wasRz   = g_viewState.editBtnResizePressed;
    bool wasCr   = g_viewState.editBtnCropPressed;
    bool wasCv   = g_viewState.editBtnConvertPressed;
    g_viewState.editBtnConvertPressed = false;
    g_viewState.editBtnRotLPressed    = false;
    g_viewState.editBtnRotRPressed    = false;
    g_viewState.editBtnMorePressed    = false;
    g_viewState.editBtnRotFreePressed = false;
    g_viewState.editBtnResizePressed  = false;
    g_viewState.editBtnCropPressed    = false;
    g_clickInToolbar = false;
    float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
    if (delta < 5.0f)
    {
        if (wasL)        DoRotateCCW(hwnd);
        else if (wasR)   DoRotateCW(hwnd);
        else if (wasMore)
        {
            g_viewState.editMoreExpanded = !g_viewState.editMoreExpanded;
            QueryPerformanceCounter(&g_editMoreFadeLastTime);
            KillTimer(hwnd, kEditMoreFadeTimerID);
            SetTimer(hwnd, kEditMoreFadeTimerID, kAnimIntervalMs, nullptr);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        else if (wasFr)  DoOpenRotateFreeDialog(hwnd);
        else if (wasRz)  DoOpenResizeDialog(hwnd);
        else if (wasCr)  DoOpenCropDialog(hwnd);
        else if (wasCv)  DoOpenConvertDialog(hwnd);
    }
    else
        InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_SaveBar(HWND hwnd, float mx, float my)
{
    if (!g_clickInSaveBar) return -1;
    g_clickInSaveBar = false;
    g_viewState.saveBarPressedBtn = 0;
    float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
    if (delta < 5.0f && g_renderer)
    {
        D2D1_RECT_F rSave    = g_renderer->GetSaveBarSaveRect();
        D2D1_RECT_F rDiscard = g_renderer->GetSaveBarDiscardRect();
        D2D1_RECT_F rSaveAs  = g_renderer->GetSaveBarSaveAsRect();
        if (mx >= rSave.left && mx <= rSave.right && my >= rSave.top && my <= rSave.bottom)
            DoSave(hwnd);
        else if (mx >= rDiscard.left && mx <= rDiscard.right && my >= rDiscard.top && my <= rDiscard.bottom)
            DoDiscard(hwnd);
        else if (mx >= rSaveAs.left && mx <= rSaveAs.right && my >= rSaveAs.top && my <= rSaveAs.bottom)
            DoSaveAs(hwnd);
    }
    else
        InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT LBUp_Strip(HWND hwnd, float mx, float my)
{
    if (!g_clickInStrip) return -1;
    g_clickInStrip = false;
    float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
    if (delta < 5.0f && g_renderer)
    {
        if (g_renderer->IsStripToggleVisible())
        {
            D2D1_RECT_F tr = g_renderer->GetStripToggleRect();
            if (mx >= tr.left && mx <= tr.right && my >= tr.top && my <= tr.bottom)
            {
                g_viewState.showThumbStrip = !g_viewState.showThumbStrip;
                SaveSettings();
                StartStripAnim(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        int offset = g_renderer->GetThumbClickOffset(mx, my);
        if (offset != INT_MIN && offset != 0 && g_navigator && !g_navigator->empty())
        {
            LeavePhoto(hwnd, [hwnd, offset] { NavigateTo(hwnd, g_navigator->jump(offset)); });
        }
    }
    return 0;
}

static LRESULT LBUp_Panel(HWND hwnd, float mx, float my)
{
    if (!g_clickInPanel) return -1;
    g_clickInPanel = false;
    float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
    if (delta < 5.0f && g_renderer)
    {
        if (g_renderer->IsDateToggleVisible())
        {
            D2D1_RECT_F r = g_renderer->GetDateToggleRect();
            if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom)
            {
                float midX = (r.left + r.right) * 0.5f;
                g_viewState.use12HourTime = (mx >= midX);
                SaveSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (g_renderer->IsGpsLinkVisible() && g_imageInfo.hasGpsDecimal)
        {
            D2D1_RECT_F r = g_renderer->GetGpsLinkRect();
            if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom)
            {
                wchar_t url[256];
                swprintf_s(url, L"https://maps.google.com/?q=%.6f,%.6f",
                           g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
        }
        if (g_renderer->IsMapCopyBtnVisible() && g_imageInfo.hasGpsDecimal)
        {
            D2D1_RECT_F r = g_renderer->GetMapCopyBtnRect();
            if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom)
            {
                wchar_t coordStr[64];
                swprintf_s(coordStr, L"%.6f, %.6f",
                           g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                if (OpenClipboard(hwnd))
                {
                    EmptyClipboard();
                    const size_t bytes = (wcslen(coordStr) + 1) * sizeof(wchar_t);
                    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
                    if (hMem)
                    {
                        memcpy(GlobalLock(hMem), coordStr, bytes);
                        GlobalUnlock(hMem);
                        SetClipboardData(CF_UNICODETEXT, hMem);
                    }
                    CloseClipboard();
                }
                g_renderer->MarkCoordsCopied();
                SetTimer(hwnd, kCopyFeedbackTimerID, 1500, nullptr);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (g_renderer->IsMapPreviewVisible() && g_imageInfo.hasGpsDecimal)
        {
            const D2D1_RECT_F ri = g_renderer->GetMapInfoRect();
            if (mx >= ri.left && mx <= ri.right && my >= ri.top && my <= ri.bottom)
            {
                // "i" butonuna tık: atfı aç/kapat (Google Maps açılmasın)
                KillTimer(hwnd, kMapAttribTimerID);
                g_viewState.mapAttribOpen = !g_viewState.mapAttribOpen;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            D2D1_RECT_F r = g_renderer->GetMapPreviewRect();
            if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom)
            {
                wchar_t url[256];
                swprintf_s(url, L"https://maps.google.com/?q=%.6f,%.6f",
                           g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
        }
        if (g_renderer->IsLocationConsentVisible())
        {
            int prevPress = g_viewState.locationConsentPress;
            g_viewState.locationConsentPress = 0;
            auto inR = [](float x, float y, const D2D1_RECT_F& r) {
                return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
            };
            if (inR(mx, my, g_renderer->GetLocationYesRect()))
            {
                g_viewState.locationConsent = LocationConsent::Enabled;
                g_locationConsentAtomic.store(1);
                SaveSettings();
                if (g_imageInfo.hasGpsDecimal)
                {
                    g_renderer->ClearMapTiles();
                    StartTileFetches(hwnd, g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                    if (g_imageInfo.gpsLocationName.empty())
                        g_imageInfo.gpsLocationName =
                            LookupLocationFromCache(g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                    if (g_imageInfo.gpsLocationName.empty())
                    {
                        const uint64_t gen = g_decodeGeneration.load();
                        const double   lat = g_imageInfo.gpsLatDecimal;
                        const double   lon = g_imageInfo.gpsLonDecimal;
                        std::thread([hwnd, lat, lon, gen]()
                        {
                            auto locName = FetchLocationCached(lat, lon);
                            if (!locName.empty() && g_decodeGeneration.load() == gen)
                            {
                                auto* loc         = new LocationResult{};
                                loc->locationName = std::move(locName);
                                loc->generation   = gen;
                                PostMessage(hwnd, WM_LOCATION_DONE, 0,
                                            reinterpret_cast<LPARAM>(loc));
                            }
                        }).detach();
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (inR(mx, my, g_renderer->GetLocationNoRect()))
            {
                g_viewState.locationConsent = LocationConsent::Disabled;
                g_locationConsentAtomic.store(2);
                SaveSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (prevPress != 0)
                InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_renderer->IsLocationToggleVisible())
        {
            D2D1_RECT_F r = g_renderer->GetLocationToggleRect();
            if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom)
            {
                if (g_viewState.locationConsent == LocationConsent::Enabled)
                {
                    g_viewState.locationConsent = LocationConsent::Disabled;
                    g_locationConsentAtomic.store(2);
                }
                else if (g_viewState.locationConsent == LocationConsent::Disabled)
                {
                    g_viewState.locationConsent = LocationConsent::Enabled;
                    g_locationConsentAtomic.store(1);
                    if (g_imageInfo.hasGpsDecimal)
                    {
                        g_renderer->ClearMapTiles();
                        StartTileFetches(hwnd, g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                        if (g_imageInfo.gpsLocationName.empty())
                            g_imageInfo.gpsLocationName =
                                LookupLocationFromCache(g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
                        if (g_imageInfo.gpsLocationName.empty())
                        {
                            const uint64_t gen = g_decodeGeneration.load();
                            const double   lat = g_imageInfo.gpsLatDecimal;
                            const double   lon = g_imageInfo.gpsLonDecimal;
                            std::thread([hwnd, lat, lon, gen]()
                            {
                                auto locName = FetchLocationCached(lat, lon);
                                if (!locName.empty() && g_decodeGeneration.load() == gen)
                                {
                                    auto* loc         = new LocationResult{};
                                    loc->locationName = std::move(locName);
                                    loc->generation   = gen;
                                    PostMessage(hwnd, WM_LOCATION_DONE, 0,
                                                reinterpret_cast<LPARAM>(loc));
                                }
                            }).detach();
                        }
                    }
                }
                SaveSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
    }
    return 0;
}

static LRESULT On_WM_LBUTTONUP(HWND hwnd, LPARAM lParam)
{
    float mx = static_cast<float>(GET_X_LPARAM(lParam));
    float my = static_cast<float>(GET_Y_LPARAM(lParam));

    LRESULT r;
    if ((r = LBUp_CropDialog(hwnd, mx, my))    != -1) return r;
    if ((r = LBUp_RotateFreeDlg(hwnd, mx, my)) != -1) return r;
    if ((r = LBUp_ResizeDlg(hwnd, mx, my))     != -1) return r;
    if ((r = LBUp_ConvertDlg(hwnd, mx, my))    != -1) return r;
    if ((r = LBUp_DeleteDlg(hwnd, mx, my))     != -1) return r;
    if (g_viewState.showShortcuts)
    {
        CloseShortcuts(hwnd);
        return 0;
    }

    bool wasDragging = g_dragging;
    g_dragging = false;
    ReleaseCapture();

    if ((r = LBUp_EditToolbar(hwnd, mx, my)) != -1) return r;
    if ((r = LBUp_SaveBar(hwnd, mx, my))     != -1) return r;

    bool needRepaint = g_viewState.infoBtnPressed
                    || g_viewState.leftArrowPressed
                    || g_viewState.rightArrowPressed
                    || g_viewState.toggleBtnPressed;
    g_viewState.infoBtnPressed    = false;
    g_viewState.leftArrowPressed  = false;
    g_viewState.rightArrowPressed = false;
    g_viewState.toggleBtnPressed  = false;
    if (needRepaint) InvalidateRect(hwnd, nullptr, FALSE);

    if ((r = LBUp_Strip(hwnd, mx, my))  != -1) return r;
    if ((r = LBUp_Panel(hwnd, mx, my))  != -1) return r;

    if (g_clickIsDeleteBtn)
    {
        g_viewState.deleteBtnPressed = false;
        float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
        if (delta < 5.0f)
            DoDelete(hwnd);
        else
            InvalidateRect(hwnd, nullptr, FALSE);
        g_clickIsDeleteBtn = false;
        return 0;
    }

    if (g_clickIsInfoButton)
    {
        float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
        if (delta < 5.0f)
        {
            g_viewState.showInfoPanel = !g_viewState.showInfoPanel;
            SaveSettings();
            StartPanelAnim(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        g_clickIsInfoButton = false;
        return 0;
    }

    if (g_mouseInArrowZone && wasDragging && g_navigator && !g_navigator->empty())
    {
        float delta = fabsf(mx - g_mouseDownX) + fabsf(my - g_mouseDownY);
        if (delta < 5.0f)
        {
            g_viewState.panX = g_panAtDragStartX;
            g_viewState.panY = g_panAtDragStartY;
            LeavePhoto(hwnd, [hwnd, left = g_clickIsLeft] { NavigateTo(hwnd, left ? g_navigator->prev() : g_navigator->next()); });
        }
    }
    g_mouseInArrowZone = false;
    return 0;
}

// ─── Remaining message handlers ──────────────────────────────────────────────

static LRESULT On_WM_MOUSEWHEEL(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
    if (IsModalOpen() && !g_viewState.showRotateFreeDialog) return 0;
    int delta = GET_WHEEL_DELTA_WPARAM(wParam);
    POINT cursor;
    cursor.x = GET_X_LPARAM(lParam);
    cursor.y = GET_Y_LPARAM(lParam);
    ScreenToClient(hwnd, &cursor);
    float cx = static_cast<float>(cursor.x);
    float cy = static_cast<float>(cursor.y);
    RECT rc;
    GetClientRect(hwnd, &rc);
    float wndW = static_cast<float>(rc.right);
    float wndH = static_cast<float>(rc.bottom);

    if (g_viewState.panelAnimWidth > 0.0f && cx >= wndW - g_viewState.panelAnimWidth)
    {
        constexpr float kScrollStep = 40.0f;
        g_viewState.panelScrollY += (delta > 0 ? -kScrollStep : kScrollStep);
        float maxScroll = 0.0f;
        if (g_renderer)
        {
            float visibleH = wndH - PanelLayout::HeaderH - g_viewState.stripAnimHeight;
            maxScroll = max(0.0f, g_renderer->GetInfoPanelContentHeight() - visibleH);
        }
        g_viewState.panelScrollY = max(0.0f, min(maxScroll, g_viewState.panelScrollY));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    if (g_viewState.stripAnimHeight > 0.0f && g_navigator && !g_navigator->empty() && !IsModalOpen())
    {
        if (cy >= wndH - g_viewState.stripAnimHeight)
        {
            LeavePhoto(hwnd, [hwnd, delta] { NavigateTo(hwnd, delta > 0 ? g_navigator->next() : g_navigator->prev()); });
            return 0;
        }
    }

    float newZoom = g_viewState.zoomTarget * (delta > 0 ? 1.15f : (1.0f / 1.15f));
    ApplyZoom(hwnd, cx, cy, newZoom);
    ShowZoomIndicator(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

static LRESULT On_WM_MOUSELEAVE(HWND hwnd)
{
    g_mouseTracking = false;
    if (g_viewState.mapAttribHover || g_viewState.mapAttribOpen)
    {
        g_viewState.mapAttribHover = false;
        g_viewState.mapAttribOpen  = false;
        KillTimer(hwnd, kMapAttribTimerID);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (!g_viewState.editDirty && g_viewState.editToolbarAlpha > 0.0f)
    {
        KillTimer(hwnd, kEditToolbarIdleTimerID);
        QueryPerformanceCounter(&g_editToolbarFadeLastTime);
        SetTimer(hwnd, kEditToolbarFadeTimerID, kAnimIntervalMs, nullptr);
    }
    if (g_viewState.editToolbarHoverBtn != 0 || g_viewState.editToolbarTooltipAlpha > 0.0f)
    {
        g_viewState.editToolbarHoverBtn    = 0;
        g_viewState.editToolbarTooltipAlpha = 0.0f;
        KillTimer(hwnd, kTooltipDelayTimerID);
        KillTimer(hwnd, kTooltipFadeTimerID);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (g_viewState.saveBarHover != 0 || g_viewState.saveBarPressedBtn != 0)
    {
        g_viewState.saveBarHover      = 0;
        g_viewState.saveBarPressedBtn = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (g_viewState.locationConsentHover != 0 || g_viewState.locationConsentPress != 0)
    {
        g_viewState.locationConsentHover = 0;
        g_viewState.locationConsentPress = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return 0;
}

static LRESULT On_WM_LBUTTONDBLCLK(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
    float cx = static_cast<float>(GET_X_LPARAM(lParam));
    float cy = static_cast<float>(GET_Y_LPARAM(lParam));

    if (IsModalOpen())
        return SendMessage(hwnd, WM_LBUTTONDOWN, wParam, lParam);

    if (g_renderer && g_renderer->IsEditToolbarVisible() && !g_viewState.editIsAnimated)
    {
        D2D1_RECT_F rL    = g_renderer->GetEditBtnRotLRect();
        D2D1_RECT_F rR    = g_renderer->GetEditBtnRotRRect();
        D2D1_RECT_F rMore = g_renderer->GetEditBtnMoreRect();
        D2D1_RECT_F rFr   = g_renderer->GetEditBtnRotFreeRect();
        D2D1_RECT_F rRz   = g_renderer->GetEditBtnResizeRect();
        D2D1_RECT_F rCr   = g_renderer->GetEditBtnCropRect();
        D2D1_RECT_F rCv   = g_renderer->GetEditBtnConvertRect();
        if ((cx >= rL.left && cx <= rL.right && cy >= rL.top && cy <= rL.bottom) ||
            (cx >= rR.left && cx <= rR.right && cy >= rR.top && cy <= rR.bottom))
        {
            if (cx >= rL.left && cx <= rL.right && cy >= rL.top && cy <= rL.bottom)
                DoRotateCCW(hwnd);
            else
                DoRotateCW(hwnd);
            return 0;
        }
        if ((cx >= rCv.left   && cx <= rCv.right   && cy >= rCv.top   && cy <= rCv.bottom)   ||
            (cx >= rMore.left && cx <= rMore.right && cy >= rMore.top && cy <= rMore.bottom) ||
            (cx >= rFr.left   && cx <= rFr.right   && cy >= rFr.top   && cy <= rFr.bottom)   ||
            (cx >= rRz.left   && cx <= rRz.right   && cy >= rRz.top   && cy <= rRz.bottom)   ||
            (cx >= rCr.left   && cx <= rCr.right   && cy >= rCr.top   && cy <= rCr.bottom))
            return SendMessage(hwnd, WM_LBUTTONDOWN, wParam, lParam);
    }

    if (g_renderer && g_renderer->IsSaveBarVisible() && g_viewState.editDirty)
    {
        D2D1_RECT_F rSave    = g_renderer->GetSaveBarSaveRect();
        D2D1_RECT_F rDiscard = g_renderer->GetSaveBarDiscardRect();
        D2D1_RECT_F rSaveAs  = g_renderer->GetSaveBarSaveAsRect();
        if ((cx >= rSave.left    && cx <= rSave.right    && cy >= rSave.top    && cy <= rSave.bottom)    ||
            (cx >= rDiscard.left && cx <= rDiscard.right && cy >= rDiscard.top && cy <= rDiscard.bottom) ||
            (cx >= rSaveAs.left  && cx <= rSaveAs.right  && cy >= rSaveAs.top  && cy <= rSaveAs.bottom))
            return SendMessage(hwnd, WM_LBUTTONDOWN, wParam, lParam);
    }

    if (HitTestArrow(hwnd, cx, cy, g_viewState.panelAnimWidth) != ArrowZone::None) return 0;
    if (HitTestInfoButton(hwnd, cx, cy, g_viewState.panelAnimWidth)) return 0;

    if (g_viewState.panelAnimWidth > 0.0f)
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (cx >= static_cast<float>(rc.right) - g_viewState.panelAnimWidth) return 0;
    }

    if (g_viewState.stripAnimHeight > 0.0f)
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (cy >= static_cast<float>(rc.bottom) - g_viewState.stripAnimHeight) return 0;
    }

    if (g_renderer && g_renderer->IsStripToggleVisible())
    {
        D2D1_RECT_F tr = g_renderer->GetStripToggleRect();
        if (cx >= tr.left && cx <= tr.right && cy >= tr.top && cy <= tr.bottom) return 0;
    }

    if (fabsf(g_viewState.zoomFactor - 1.0f) < 0.02f &&
        fabsf(g_viewState.zoomTarget - 1.0f) < 0.02f)
    {
        ApplyZoom(hwnd, cx, cy, 2.5f);
    }
    else
    {
        ResetZoom(hwnd);
        return 0;
    }
    ShowZoomIndicator(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
    return 0;
}

// The photo on screen, or the one being loaded.
static std::wstring ShownPath()
{
    if (!g_edit.filePath.empty() || !g_navigator) return g_edit.filePath;
    return g_navigator->current();
}

static void LoadSavedThumbnail(const SaveDoneResult& r)
{
    if (g_renderer && !r.pixels.empty() && r.width > 0 && r.height > 0)
    {
        constexpr UINT kTargetH = static_cast<UINT>(StripLayout::ThumbH);
        const float aspect = static_cast<float>(r.width) / static_cast<float>(r.height);
        const UINT  thumbH = kTargetH;
        const UINT  thumbW = max(1u, static_cast<UINT>(thumbH * aspect));
        std::vector<uint8_t> tp(static_cast<size_t>(thumbW) * thumbH * 4);
        for (UINT dy = 0; dy < thumbH; ++dy)
            for (UINT dx = 0; dx < thumbW; ++dx)
            {
                UINT sy = dy * r.height / thumbH;
                UINT sx = dx * r.width  / thumbW;
                const uint8_t* s = &r.pixels[(static_cast<size_t>(sy) * r.width + sx) * 4];
                uint8_t*       d = &tp[(static_cast<size_t>(dy) * thumbW + dx) * 4];
                d[0]=s[0]; d[1]=s[1]; d[2]=s[2]; d[3]=s[3];
            }
        g_renderer->LoadThumbnail(r.savedPath, tp.data(), thumbW, thumbH);
    }
}

// The file on screen was just rewritten: whatever was decoded from it before is out of date.
static void ReloadIfShown(HWND hwnd, const std::wstring& savedPath)
{
    const std::wstring shown = ShownPath();
    if (g_edit.isDirty || shown.empty() || _wcsicmp(shown.c_str(), savedPath.c_str()) != 0) return;
    g_edit.pixels.clear();
    StartDecode(hwnd, shown);
}

static LRESULT On_WM_SAVE_DONE(HWND hwnd, LPARAM lParam)
{
    auto* r = reinterpret_cast<SaveDoneResult*>(lParam);
    g_isSaving.store(false);
    g_batchRunning.store(false);
    g_savingEdit = false;
    auto leave = std::move(g_leaveAfterSave);
    g_leaveAfterSave = nullptr;
    if (!r->success || r->generation != g_decodeGeneration.load()) leave = nullptr;
    const bool close = g_closeAfterSave && r->success;
    g_closeAfterSave = false;
    if (close)
    {
        delete r;
        DestroyWindow(hwnd);
        return 0;
    }
    if (r->isBatch)
    {
        ShowToast(hwnd, BatchSummary(r->batch), 8000, r->batch.saved > 0 && !r->batch.stopped);
        delete r;
        return 0;
    }
    if (r->success) ForgetFile(r->savedPath);
    if (r->isConvert)
    {
        UpdateWindowTitle(hwnd, ShownPath());
        if (r->success)
        {
            ReloadIfShown(hwnd, r->savedPath);
            SetTimer(hwnd, kDirChangeTimerID, 200, nullptr);
            ShowToast(hwnd, L"Saved as " + r->savedPath.substr(r->savedPath.find_last_of(L"\\/") + 1), kToastHoldMs, true);
        }
        else
        {
            ShowToast(hwnd, L"", 0);
            g_viewState.noticeKind = r->isRepack ? 3 : 1;
            g_viewState.showUnsavedWarningDialog = true;
            g_viewState.deleteDlgHoverBtn   = 0;
            g_viewState.deleteDlgPressedBtn = 0;
            g_viewState.dialogAlpha = 0.0f;
            QueryPerformanceCounter(&g_dialogFadeLastTime);
            KillTimer(hwnd, kDialogFadeTimerID);
            SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
        }
        delete r;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (!r->success)      ShowToast(hwnd, L"", 0);
    else if (r->isSaveAs) ShowToast(hwnd, L"Saved as " + r->savedPath.substr(r->savedPath.find_last_of(L"\\/") + 1), kToastHoldMs, true);
    else                  ShowToast(hwnd, L"Changes saved", kToastHoldMs, true);
    if (r->success && r->generation != g_decodeGeneration.load())
    {
        ReloadIfShown(hwnd, r->savedPath);
        LoadSavedThumbnail(*r);
    }
    else if (r->success)
    {
        if (r->isSaveAs) {
            g_edit.filePath = r->savedPath;
            g_edit.format   = r->format;
        }
        g_edit.isDirty        = false;
        g_viewState.editDirty = false;
        g_viewState.saveBarAlpha = 0.0f;
        KillTimer(hwnd, kSaveBarFadeTimerID);
        g_viewState.editToolbarAlpha = 1.0f;
        KillTimer(hwnd, kEditToolbarFadeTimerID);
        KillTimer(hwnd, kEditToolbarIdleTimerID);
        SetTimer(hwnd, kEditToolbarIdleTimerID, 2000, nullptr);
        if (g_edit.width > 0 && g_edit.height > 0)
        {
            // Info panel reads g_imageInfo; keep it in step with what was just written
            g_imageInfo.width  = static_cast<int>(g_edit.width);
            g_imageInfo.height = static_cast<int>(g_edit.height);
            g_imageInfo.format = r->format;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(r->savedPath.c_str(), GetFileExInfoStandard, &fad))
                g_imageInfo.fileSizeBytes =
                    (static_cast<int64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            if (r->isSaveAs)
            {
                const auto sep = r->savedPath.find_last_of(L"\\/");
                g_imageInfo.filename = (sep != std::wstring::npos) ? r->savedPath.substr(sep + 1) : r->savedPath;
            }
        }
        if (r->isSaveAs && r->origPath != r->savedPath)
            ForgetFile(r->origPath);
        {
            std::lock_guard<std::mutex> lk(g_metaCacheMutex);
            ImageInfo updatedMeta = g_imageInfo;
            updatedMeta.format    = r->format;
            g_metaCache[r->savedPath] = std::move(updatedMeta);
        }
        {
            std::lock_guard<std::mutex> lk(g_cacheMutex);
            if (!g_edit.pixels.empty() && g_edit.width > 0 && g_edit.height > 0)
            {
                if (g_decodeCache.size() >= kCacheMaxSize)
                {
                    auto oldest = g_decodeCache.begin();
                    delete oldest->second;
                    g_decodeCache.erase(oldest);
                }
                auto* cached        = new DecodeResult();
                cached->path        = r->savedPath;
                cached->pixels      = g_edit.pixels;
                cached->width       = g_edit.width;
                cached->height      = g_edit.height;
                cached->info        = g_imageInfo;
                cached->info.format = r->format;
                g_decodeCache[r->savedPath] = cached;
            }
        }
        LoadSavedThumbnail(*r);
    }
    else
    {
        g_viewState.noticeKind = 2;
        g_viewState.showUnsavedWarningDialog = true;
        g_viewState.deleteDlgHoverBtn   = 0;
        g_viewState.deleteDlgPressedBtn = 0;
        g_viewState.dialogAlpha = 0.0f;
        QueryPerformanceCounter(&g_dialogFadeLastTime);
        KillTimer(hwnd, kDialogFadeTimerID);
        SetTimer(hwnd, kDialogFadeTimerID, kAnimIntervalMs, nullptr);
    }
    delete r;
    InvalidateRect(hwnd, nullptr, FALSE);
    if (leave) leave();
    return 0;
}

static LRESULT On_WM_DECODE_DONE(HWND hwnd, LPARAM lParam)
{
    auto* result = reinterpret_cast<DecodeResult*>(lParam);
    if (result->generation == g_decodeGeneration.load() && g_renderer)
    {
        const bool tilesAlreadyStarted = g_imageInfo.hasGpsDecimal;
        ApplyDecodeResult(hwnd, result);
        TriggerPrefetch();
        TriggerLocationPrefetch();
        UpdateStripSlots(hwnd);
        TriggerThumbFetches(hwnd);
        if (g_imageInfo.hasGpsDecimal && !tilesAlreadyStarted
            && g_viewState.locationConsent == LocationConsent::Enabled)
            StartTileFetches(hwnd, g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
    }
    delete result;
    return 0;
}

static LRESULT On_WM_META_DONE(HWND hwnd, LPARAM lParam)
{
    auto* meta = reinterpret_cast<MetaResult*>(lParam);
    if (meta->generation == g_decodeGeneration.load())
    {
        meta->info.filename      = g_imageInfo.filename;
        meta->info.fileSizeBytes = g_imageInfo.fileSizeBytes;
        g_imageInfo = std::move(meta->info);
        if (g_imageInfo.hasGpsDecimal && g_viewState.locationConsent == LocationConsent::Enabled)
            StartTileFetches(hwnd, g_imageInfo.gpsLatDecimal, g_imageInfo.gpsLonDecimal);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    delete meta;
    return 0;
}

static LRESULT On_WM_LOCATION_DONE(HWND hwnd, LPARAM lParam)
{
    auto* loc = reinterpret_cast<LocationResult*>(lParam);
    if (loc->generation == g_decodeGeneration.load())
    {
        g_imageInfo.gpsLocationName = std::move(loc->locationName);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    delete loc;
    return 0;
}

static LRESULT On_WM_PREVIEW_DONE(HWND hwnd, LPARAM lParam)
{
    auto* prev = reinterpret_cast<PreviewResult*>(lParam);
    if (prev->generation == g_decodeGeneration.load()
        && g_renderer && !prev->pixels.empty())
    {
        g_renderer->LoadImageFromPixels(
            prev->pixels.data(), prev->width, prev->height, L"");
        g_edit.filePath = prev->path;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    delete prev;
    return 0;
}

static LRESULT On_WM_THUMB_DONE(HWND hwnd, LPARAM lParam)
{
    auto* result = reinterpret_cast<ThumbResult*>(lParam);
    if (g_renderer && !result->pixels.empty())
    {
        g_renderer->LoadThumbnail(result->path,
                                  result->pixels.data(),
                                  result->width,
                                  result->height);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    delete result;
    return 0;
}

static LRESULT On_WM_TILE_DONE(HWND hwnd, LPARAM lParam)
{
    auto* result = reinterpret_cast<TileFetchResult*>(lParam);
    if (result->cancelToken == g_tileCancel.load() && g_renderer && !result->pixels.empty())
    {
        g_renderer->UploadMapTileRaw(result->zoom, result->x, result->y,
                                     result->pixels.data(), result->width, result->height);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    delete result;
    return 0;
}

static LRESULT On_WM_DESTROY(HWND hwnd)
{
    SaveWindowPlacement(hwnd);
    ++g_decodeGeneration;
    { std::lock_guard<std::mutex> lk(g_bg.mutex); g_bg.stop = true; g_bg.jobs.clear(); g_bg.desired.clear(); }
    g_bg.cv.notify_all();
    ++g_tileCancel;
    if (g_decodeThread.joinable())
        g_decodeThread.detach();
    KillTimer(hwnd, kZoomIndicatorTimerID);
    KillTimer(hwnd, kPanelAnimTimerID);
    KillTimer(hwnd, kAnimTimerID);
    KillTimer(hwnd, kZoomAnimTimerID);
    KillTimer(hwnd, kStripAnimTimerID);
    KillTimer(hwnd, kIndexIdleTimerID);
    KillTimer(hwnd, kIndexFadeTimerID);
    KillTimer(hwnd, kZoomFadeTimerID);
    KillTimer(hwnd, kCopyFeedbackTimerID);
    KillTimer(hwnd, kEditToolbarIdleTimerID);
    KillTimer(hwnd, kEditToolbarFadeTimerID);
    KillTimer(hwnd, kTooltipDelayTimerID);
    KillTimer(hwnd, kTooltipFadeTimerID);
    KillTimer(hwnd, kDialogFadeTimerID);
    KillTimer(hwnd, kSaveBarFadeTimerID);
    KillTimer(hwnd, kEditMoreFadeTimerID);
    KillTimer(hwnd, kDirChangeTimerID);
    KillTimer(hwnd, kToastTimerID);
    StopLocationPrefetchThread();
    SaveLocationCache();
    StopDirectoryWatcher();
    timeEndPeriod(1);
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        for (auto& [path, result] : g_decodeCache)
            delete result;
        g_decodeCache.clear();
    }
    delete g_navigator; g_navigator = nullptr;
    delete g_renderer;  g_renderer  = nullptr;
    PostQuitMessage(0);
    return 0;
}

static void OpenDropped(HWND hwnd, const std::vector<std::wstring>& paths)
{
    if (IsModalOpen()) return;

    std::wstring photo;
    for (const auto& p : paths)
    {
        const DWORD attr = GetFileAttributesW(p.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) continue;
        if (attr & FILE_ATTRIBUTE_DIRECTORY)      photo = FolderNavigator::FirstPhotoIn(p);
        else if (FolderNavigator::IsSupported(p)) photo = p;
        if (!photo.empty()) break;
    }
    if (photo.empty())
    {
        ShowToast(hwnd, L"No photo Lumina can open", kToastHoldMs);
        return;
    }

    LeavePhoto(hwnd, [hwnd, photo] {
        delete g_navigator;
        g_navigator = new FolderNavigator(photo);
        StartBackgroundWorker(hwnd);
        NavigateTo(hwnd, photo);
        if (!g_navigator->directory().empty())
            StartDirectoryWatcher(hwnd, g_navigator->directory());
    });
}

static LRESULT On_WM_DROPFILES(HWND hwnd, HDROP drop)
{
    std::vector<std::wstring> paths;
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count; ++i)
    {
        std::wstring p(DragQueryFileW(drop, i, nullptr, 0), L'\0');
        if (DragQueryFileW(drop, i, p.data(), static_cast<UINT>(p.size()) + 1)) paths.push_back(std::move(p));
    }
    DragFinish(drop);
    if (!IsWindowEnabled(hwnd)) return 0;  // a file dialog is open
    SetForegroundWindow(hwnd);
    OpenDropped(hwnd, paths);
    return 0;
}

// --- WndProc ---

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
        g_renderer = new Renderer(hwnd);
        ApplyTitleBarTheme(hwnd);
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_DROPFILES:
        return On_WM_DROPFILES(hwnd, reinterpret_cast<HDROP>(wParam));

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        if (g_renderer) g_renderer->Render(g_viewState, &g_imageInfo);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE:
    {
        UINT w = LOWORD(lParam), h = HIWORD(lParam);
        if (g_renderer) g_renderer->Resize(w, h);
        return 0;
    }

    case WM_MOUSEWHEEL:
        return On_WM_MOUSEWHEEL(hwnd, wParam, lParam);

    case WM_LBUTTONDOWN:
        return On_WM_LBUTTONDOWN(hwnd, lParam);

    case WM_MOUSEMOVE:
        return On_WM_MOUSEMOVE(hwnd, lParam);

    case WM_MOUSELEAVE:
        return On_WM_MOUSELEAVE(hwnd);

    case WM_LBUTTONUP:
        return On_WM_LBUTTONUP(hwnd, lParam);

    case WM_LBUTTONDBLCLK:
        return On_WM_LBUTTONDBLCLK(hwnd, wParam, lParam);

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && g_viewState.controlsHidden)
        {
            SetCursor(nullptr);
            return TRUE;
        }
        if (LOWORD(lParam) == HTCLIENT && g_renderer && g_renderer->IsGpsLinkVisible())
        {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            float cx = static_cast<float>(pt.x);
            float cy = static_cast<float>(pt.y);
            D2D1_RECT_F r = g_renderer->GetGpsLinkRect();
            if (cx >= r.left && cx <= r.right && cy >= r.top && cy <= r.bottom)
            {
                SetCursor(LoadCursor(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_KEYDOWN:
        return On_WM_KEYDOWN(hwnd, wParam);

    case WM_CHAR:
        return On_WM_CHAR(hwnd, wParam);

    case WM_TIMER:
        return On_WM_TIMER(hwnd, wParam);

    case WM_FILE_CHANGED:
        // Watcher thread'den gelen bildirim — debounce: 200ms sonra işle
        SetTimer(hwnd, kDirChangeTimerID, 200, nullptr);
        return 0;

    case WM_SAVE_DONE:
        return On_WM_SAVE_DONE(hwnd, lParam);

    case WM_BATCH_PROGRESS:
        return On_WM_BATCH_PROGRESS(hwnd, wParam, lParam);

    case WM_DECODE_DONE:
        return On_WM_DECODE_DONE(hwnd, lParam);

    case WM_META_DONE:
        return On_WM_META_DONE(hwnd, lParam);

    case WM_LOCATION_DONE:
        return On_WM_LOCATION_DONE(hwnd, lParam);

    case WM_PREVIEW_DONE:
        return On_WM_PREVIEW_DONE(hwnd, lParam);

    case WM_THUMB_DONE:
        return On_WM_THUMB_DONE(hwnd, lParam);

    case WM_TILE_DONE:
        return On_WM_TILE_DONE(hwnd, lParam);

    case WM_SETTINGCHANGE:
        if (lParam && lstrcmpW(reinterpret_cast<LPCWSTR>(lParam), L"ImmersiveColorSet") == 0)
            ApplyTitleBarTheme(hwnd);
        return 0;

    case WM_CLOSE:
        CloseViewer(hwnd);
        return 0;

    case WM_QUERYENDSESSION:
        // A folder conversion only adds finished files, so it may be cut short; a save may not
        return !g_isSaving.load() || g_batchRunning.load();

    case WM_DESTROY:
        return On_WM_DESTROY(hwnd);
    }

    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// --- WinMain ---

int WINAPI WinMain(
    _In_     HINSTANCE hInstance,
    _In_opt_ HINSTANCE,
    _In_     LPSTR,
    _In_     int nCmdShow)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Yüksek çözünürlüklü timer — 7ms animasyon intervalinin doğru çalışması için
    timeBeginPeriod(1);
    QueryPerformanceFrequency(&g_qpcFreq);

    std::wstring exePath(32768, L'\0');
    DWORD exeLength = GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size()));
    if (!exeLength || exeLength >= exePath.size()) return 1;
    exePath.resize(exeLength);
    g_portableData = PortableDataDirectory(exePath);
    LoadSettings();
    GpuHevc::Enable();
    LoadLocationCache();
    StartLocationPrefetchThread();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring filePath;
    if (argc >= 2 && *argv[1])
    {
        // Same spelling as the navigator's paths; the Recycle Bin also needs a full path
        wchar_t* full = _wfullpath(nullptr, argv[1], 0);
        filePath = full ? full : argv[1];
        free(full);
    }
    LocalFree(argv);

    WNDCLASSEX wc    = {};
    wc.cbSize        = sizeof(WNDCLASSEX);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"LuminaWindow";
    wc.hIcon         = LoadIcon(hInstance, MAKEINTRESOURCE(101));
    wc.hIconSm       = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(101), IMAGE_ICON, 16, 16, 0);
    RegisterClassEx(&wc);

    std::wstring title = L"Lumina";
    if (!filePath.empty())
    {
        auto pos = filePath.find_last_of(L"\\/");
        std::wstring name = (pos != std::wstring::npos) ? filePath.substr(pos + 1) : filePath;
        title = name + L" \u2014 Lumina";
    }

    int winX = g_savedWindowRect.valid ? g_savedWindowRect.x : CW_USEDEFAULT;
    int winY = g_savedWindowRect.valid ? g_savedWindowRect.y : CW_USEDEFAULT;
    int winW = g_savedWindowRect.valid ? g_savedWindowRect.w : 1280;
    int winH = g_savedWindowRect.valid ? g_savedWindowRect.h : 800;

    HWND hwnd = CreateWindowEx(
        0,
        L"LuminaWindow",
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        winX, winY, winW, winH,
        nullptr, nullptr, hInstance, nullptr
    );

    if (!hwnd)
    {
        CoUninitialize();
        return -1;
    }

    if (!filePath.empty())
    {
        g_navigator = new FolderNavigator(filePath);

        // Başlangıç index/total'ı hemen ayarla (ilk frame'den önce göster)
        if (!g_navigator->empty())
        {
            g_viewState.imageIndex = g_navigator->index() + 1;
            g_viewState.imageTotal = g_navigator->total();
        }

        StartBackgroundWorker(hwnd);
        StartDecode(hwnd, filePath);

        UpdateStripSlots(hwnd);

        // Dizin değişikliklerini izle (eklenen/silinen resimler → filmstrip güncellenir)
        if (!g_navigator->directory().empty())
            StartDirectoryWatcher(hwnd, g_navigator->directory());
    }
    else
        g_imageInfo.errorMessage = kEmptyHint;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
