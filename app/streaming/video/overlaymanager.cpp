#include "overlaymanager.h"
#include "path.h"
#include "settings/streamingpreferences.h"
#include "streaming/video/imageadjustments.h"

#include <array>
#include <chrono>
#include <memory>

#if defined(HAVE_LIBPLACEBO_VULKAN) && defined(Q_OS_LINUX)
#include "streaming/displaypresentlatency.h"
#include "streaming/latencybenchmarkcontrol.h"
#include "streaming/latencyprobe.h"
#include "streaming/streamhealthtelemetry.h"
#include "streaming/streampipelinetelemetry.h"
#include "streaming/session.h"
#define HAVE_LATENCY_PROBE 1
#endif

#include <QString>

#include <string.h>

using namespace Overlay;

namespace {

// Render these from the shared atomic settings, not from saved telemetry text.
// Thus an adjustment stays editable even when benchmark telemetry is frozen.
void appendMainImageAdjustments(char* text, std::size_t length)
{
    const auto state = ImageAdjustments::snapshot();
    const bool editing = ImageAdjustments::isMainOsdEditing();
    const bool hdr = ImageAdjustments::isHdrStreamActive();

    char lines[320];
    SDL_snprintf(lines, sizeof(lines),
                 "\n\nIMAGE ADJUSTMENTS (Y): %s  %s\n"
                 "%s Saturation        %.1f\n"
                 "%s Sharpening        %.1f%s",
                 state.enabled ? "ON" : "OFF",
                 editing ? "[EDITING - D-pad]" : "[L1+R1+RS to edit]",
                 editing && ImageAdjustments::selectedRow() == 0 ? ">" : " ",
                 state.saturation,
                 editing && ImageAdjustments::selectedRow() == 1 ? ">" : " ",
                 state.sharpening,
                 hdr ? "  [OFF in HDR]" : "");
    SDL_strlcat(text, lines, length);
}

} // namespace

#ifdef HAVE_LATENCY_PROBE
namespace {

constexpr int kTelemetryGraphPlotHeight = 88;
constexpr int kTelemetryGraphRowGap = 8;
constexpr int kTelemetryGraphPanelPadding = 8;
constexpr int kTelemetryGraphSurfaceGap = 24;
constexpr std::size_t kTelemetryGraphSurfacePoolSize = 3;
constexpr float kTelemetryGraphScaleStepMs = 5.0f;
constexpr float kTelemetryGraphMinScaleMs = 5.0f;
void blitGraphLabel(SDL_Surface* destination,
                    TTF_Font* font,
                    const char* text,
                    int x,
                    int y,
                    SDL_Color color)
{
    SDL_Surface* shadow = TTF_RenderUTF8_Blended(font, text, {0, 0, 0, 255});
    SDL_Surface* label = TTF_RenderUTF8_Blended(font, text, color);

    if (shadow != nullptr) {
        SDL_Rect dst = {x + 1, y + 1, shadow->w, shadow->h};
        SDL_BlitSurface(shadow, nullptr, destination, &dst);
        SDL_FreeSurface(shadow);
    }
    if (label != nullptr) {
        SDL_Rect dst = {x, y, label->w, label->h};
        SDL_BlitSurface(label, nullptr, destination, &dst);
        SDL_FreeSurface(label);
    }
}

float graphScaleMaxMs(const StreamPipelineTelemetry::GraphSeries& series)
{
    float maximumMs = 0.0f;
    for (std::size_t i = 0; i < StreamPipelineTelemetry::kGraphColumns; ++i) {
        if (series.valid[i] && series.maximumMs[i] > maximumMs) {
            maximumMs = series.maximumMs[i];
        }
    }

    if (maximumMs <= kTelemetryGraphMinScaleMs) {
        return kTelemetryGraphMinScaleMs;
    }

    const int completeSteps = static_cast<int>(maximumMs / kTelemetryGraphScaleStepMs);
    float scaleMaxMs = static_cast<float>(completeSteps) * kTelemetryGraphScaleStepMs;
    if (scaleMaxMs < maximumMs) {
        scaleMaxMs += kTelemetryGraphScaleStepMs;
    }
    return scaleMaxMs;
}

int graphValueToY(float valueMs, int plotY, float scaleMaxMs)
{
    if (valueMs < 0.0f) {
        valueMs = 0.0f;
    }
    if (valueMs > scaleMaxMs) {
        valueMs = scaleMaxMs;
    }

    const int usableHeight = kTelemetryGraphPlotHeight - 3;
    const int scaled = static_cast<int>(
            (valueMs / scaleMaxMs) * usableHeight + 0.5f);
    return plotY + kTelemetryGraphPlotHeight - 2 - scaled;
}

void drawTelemetryGraph(SDL_Surface* surface,
                        int plotX,
                        int plotY,
                        const StreamPipelineTelemetry::GraphSeries& series,
                        float scaleMaxMs,
                        double framePeriodMs,
                        bool drawFramePeriod,
                        SDL_Color color,
                        bool backgroundOnly)
{
    const Uint32 background = SDL_MapRGBA(surface->format, 0, 0, 0, 0x70);
    const Uint32 grid = SDL_MapRGBA(surface->format,
                                    color.r / 3,
                                    color.g / 3,
                                    color.b / 3,
                                    0x70);
    const Uint32 border = SDL_MapRGBA(surface->format,
                                      color.r / 2,
                                      color.g / 2,
                                      color.b / 2,
                                      0xB0);
    const Uint32 reference = SDL_MapRGBA(surface->format,
                                         color.r,
                                         color.g,
                                         color.b,
                                         0x70);
    const Uint32 trace = SDL_MapRGBA(surface->format,
                                     color.r,
                                     color.g,
                                     color.b,
                                     0xD0);

    SDL_Rect plot = {plotX,
                     plotY,
                     static_cast<int>(StreamPipelineTelemetry::kGraphColumns),
                     kTelemetryGraphPlotHeight};
    if (backgroundOnly) {
        SDL_FillRect(surface, &plot, background);

        for (float ms = kTelemetryGraphScaleStepMs;
             ms < scaleMaxMs;
             ms += kTelemetryGraphScaleStepMs) {
            const int y = graphValueToY(ms, plotY, scaleMaxMs);
            SDL_Rect line = {plotX, y,
                             static_cast<int>(StreamPipelineTelemetry::kGraphColumns), 1};
            SDL_FillRect(surface, &line, grid);
        }

        SDL_Rect top = {plotX, plotY,
                        static_cast<int>(StreamPipelineTelemetry::kGraphColumns), 1};
        SDL_Rect bottomLine = {plotX, plotY + kTelemetryGraphPlotHeight - 1,
                               static_cast<int>(StreamPipelineTelemetry::kGraphColumns), 1};
        SDL_Rect left = {plotX, plotY, 1, kTelemetryGraphPlotHeight};
        SDL_Rect right = {plotX + static_cast<int>(StreamPipelineTelemetry::kGraphColumns) - 1,
                          plotY, 1, kTelemetryGraphPlotHeight};
        SDL_FillRect(surface, &top, border);
        SDL_FillRect(surface, &bottomLine, border);
        SDL_FillRect(surface, &left, border);
        SDL_FillRect(surface, &right, border);
    }
    else {
        if (drawFramePeriod && framePeriodMs > 0.0 &&
                framePeriodMs < scaleMaxMs) {
            const int y = graphValueToY(static_cast<float>(framePeriodMs), plotY, scaleMaxMs);
            SDL_Rect line = {plotX + 1, y,
                             static_cast<int>(StreamPipelineTelemetry::kGraphColumns) - 2, 1};
            SDL_FillRect(surface, &line, reference);
        }

        const int bottom = plotY + kTelemetryGraphPlotHeight - 2;
        for (std::size_t i = 1; i + 1 < StreamPipelineTelemetry::kGraphColumns; ++i) {
            if (!series.valid[i]) {
                continue;
            }

            const int y = graphValueToY(series.maximumMs[i], plotY, scaleMaxMs);
            SDL_Rect bar = {plotX + static_cast<int>(i),
                            y,
                            1,
                            bottom - y + 1};
            SDL_FillRect(surface, &bar, trace);
        }
    }
}

using SurfacePtr = std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)>;

struct GraphSurfacePool {
    std::mutex mutex;
    std::array<SDL_Surface*, kTelemetryGraphSurfacePoolSize> freeSurfaces {};

    ~GraphSurfacePool()
    {
        for (SDL_Surface* surface : freeSurfaces) {
            if (surface != nullptr) {
                surface->userdata = nullptr;
                SDL_FreeSurface(surface);
            }
        }
    }
};

GraphSurfacePool& graphSurfacePool()
{
    static GraphSurfacePool pool;
    return pool;
}

struct GraphCache {
    SurfacePtr background {nullptr, SDL_FreeSurface};
    std::array<float, 7> scales {};
};

SDL_Surface* renderTelemetryGraphs(TTF_Font* font, SDL_Color color,
                                   const StreamPipelineTelemetry::GraphSnapshot& graphs,
                                   GraphCache& cache)
{
    if (font == nullptr) {
        return nullptr;
    }

    struct GraphRow {
        const char* label;
        const StreamPipelineTelemetry::GraphSeries* series;
        bool drawFramePeriod;
        bool dynamicLabel;
    };

    StreamPipelineTelemetry::GraphSeries displayPresent;
    DisplayPresentLatency::graphSnapshot(displayPresent);

    int queuedFrames = LiGetPendingVideoFrames();
    if (queuedFrames < 0) {
        queuedFrames = 0;
    }
    else if (queuedFrames > 15) {
        queuedFrames = 15;
    }

    char networkBufferLabel[128];
    SDL_snprintf(networkBufferLabel, sizeof(networkBufferLabel),
                 "Network buffer (0-%.0f ms) | queue %d/15",
                 graphs.networkBufferConfiguredMs, queuedFrames);

    const GraphRow rows[] = {
        {"Host frame interval", &graphs.hostFrameInterval, true, false},
        {"First packet interval", &graphs.firstPacketInterval, true, false},
        {"Complete frame interval", &graphs.completeFrameInterval, true, false},
        {"Present interval", &graphs.presentInterval, true, false},
        {"First packet -> complete", &graphs.firstPacketToComplete, false, false},
        {networkBufferLabel, &graphs.networkBufferReserve, false, true},
        {"Input -> display present", &displayPresent, false, false},
    };
    const std::size_t rowCount = sizeof(rows) / sizeof(rows[0]);

    const int fontHeight = TTF_FontHeight(font);
    const int titleHeight = fontHeight + 6;
    const int labelHeight = fontHeight + 2;
    const int rowHeight = labelHeight + kTelemetryGraphPlotHeight + kTelemetryGraphRowGap;
    const int width = kTelemetryGraphPanelPadding * 2 +
            static_cast<int>(StreamPipelineTelemetry::kGraphColumns);
    const int height = kTelemetryGraphPanelPadding * 2 + titleHeight +
            static_cast<int>(rowCount) * rowHeight;

    std::array<float, 7> scales {};
    for (std::size_t i = 0; i < rowCount; ++i) {
        scales[i] = graphScaleMaxMs(*rows[i].series);
    }
    if (graphs.networkBufferConfiguredMs > 0.0) {
        scales[5] = static_cast<float>(graphs.networkBufferConfiguredMs);
    }
    if (!cache.background || cache.scales != scales) {
        cache.background.reset(SDL_CreateRGBSurfaceWithFormat(
                0, width, height, 32, SDL_PIXELFORMAT_ARGB8888));
        if (!cache.background) {
            return nullptr;
        }
        cache.scales = scales;
        SDL_Surface* background = cache.background.get();
        // Copy pixels exactly, including alpha, into each upload-owned surface.
        SDL_SetSurfaceBlendMode(background, SDL_BLENDMODE_NONE);
        SDL_FillRect(background, nullptr, 0);
        blitGraphLabel(background, font, "10s history",
                       kTelemetryGraphPanelPadding, kTelemetryGraphPanelPadding, color);
        int y = kTelemetryGraphPanelPadding + titleHeight;
        for (std::size_t i = 0; i < rowCount; ++i) {
            if (!rows[i].dynamicLabel) {
                char label[96];
                SDL_snprintf(label, sizeof(label), "%s (0-%.0f ms)",
                             rows[i].label, static_cast<double>(scales[i]));
                blitGraphLabel(background, font, label,
                               kTelemetryGraphPanelPadding, y, color);
            }
            y += labelHeight;
            drawTelemetryGraph(background, kTelemetryGraphPanelPadding, y,
                               *rows[i].series, scales[i], 0, false, color, true);
            y += kTelemetryGraphPlotHeight + kTelemetryGraphRowGap;
        }
    }

    // Upload takes ownership asynchronously, so a surface only becomes reusable
    // after libplacebo invokes its transfer-completion callback.
    SDL_Surface* surface = Overlay::acquireDebugGraphSurface(width, height);
    if (surface == nullptr) {
        return nullptr;
    }
    SDL_BlitSurface(cache.background.get(), nullptr, surface, nullptr);
    SDL_SetSurfaceBlendMode(surface, SDL_BLENDMODE_BLEND);
    int y = kTelemetryGraphPanelPadding + titleHeight + labelHeight;
    for (std::size_t i = 0; i < rowCount; ++i) {
        if (rows[i].dynamicLabel) {
            blitGraphLabel(surface, font, rows[i].label,
                           kTelemetryGraphPanelPadding, y - labelHeight, color);
        }

        drawTelemetryGraph(surface, kTelemetryGraphPanelPadding, y,
                           *rows[i].series, scales[i], graphs.framePeriodMs,
                           rows[i].drawFramePeriod, color, false);
        y += rowHeight;
    }

    return surface;
}

SDL_Surface* combineDebugOverlaySurfaces(SDL_Surface* textSurface,
                                         SDL_Surface* graphSurface)
{
    if (graphSurface == nullptr) {
        return textSurface;
    }
    if (textSurface == nullptr) {
        return graphSurface;
    }

    const int width = textSurface->w + kTelemetryGraphSurfaceGap + graphSurface->w;
    const int height = textSurface->h > graphSurface->h ? textSurface->h : graphSurface->h;
    SDL_Surface* combined = SDL_CreateRGBSurfaceWithFormat(
            0, width, height, 32, SDL_PIXELFORMAT_ARGB8888);
    if (combined == nullptr) {
        SDL_FreeSurface(graphSurface);
        return textSurface;
    }

    SDL_SetSurfaceBlendMode(combined, SDL_BLENDMODE_BLEND);
    SDL_FillRect(combined, nullptr, SDL_MapRGBA(combined->format, 0, 0, 0, 0));

    SDL_Rect textDst = {0, 0, textSurface->w, textSurface->h};
    SDL_BlitSurface(textSurface, nullptr, combined, &textDst);

    SDL_Rect graphDst = {textSurface->w + kTelemetryGraphSurfaceGap,
                         0,
                         graphSurface->w,
                         graphSurface->h};
    SDL_BlitSurface(graphSurface, nullptr, combined, &graphDst);

    SDL_FreeSurface(textSurface);
    SDL_FreeSurface(graphSurface);
    return combined;
}

} // namespace

SDL_Surface* Overlay::acquireDebugGraphSurface(int width, int height)
{
    GraphSurfacePool& pool = graphSurfacePool();
    {
        std::lock_guard<std::mutex> lock(pool.mutex);
        for (SDL_Surface*& candidate : pool.freeSurfaces) {
            if (candidate == nullptr) {
                continue;
            }

            SDL_Surface* surface = candidate;
            candidate = nullptr;
            if (surface->w == width && surface->h == height &&
                    surface->format->format == SDL_PIXELFORMAT_ARGB8888) {
                return surface;
            }

            surface->userdata = nullptr;
            SDL_FreeSurface(surface);
        }
    }

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(
            0, width, height, 32, SDL_PIXELFORMAT_ARGB8888);
    if (surface != nullptr) {
        // Mark only graph-upload surfaces. Other overlay surfaces continue to
        // use their existing free-on-upload-complete behavior.
        surface->userdata = &pool;
    }
    return surface;
}

bool Overlay::recycleDebugGraphSurface(SDL_Surface* surface)
{
    if (surface == nullptr) {
        return false;
    }

    GraphSurfacePool& pool = graphSurfacePool();
    if (surface->userdata != &pool) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(pool.mutex);
        for (SDL_Surface*& candidate : pool.freeSurfaces) {
            if (candidate == nullptr) {
                candidate = surface;
                return true;
            }
        }
    }

    // More than three transfers in flight is allowed; only the excess surface
    // falls back to the old free behavior rather than growing the pool.
    surface->userdata = nullptr;
    SDL_FreeSurface(surface);
    return true;
}
#endif

OverlayManager::OverlayManager() :
    m_Renderer(nullptr),
    m_FontData(Path::readDataFile("ModeSeven.ttf"))
{
    memset(m_Overlays, 0, sizeof(m_Overlays));

#ifdef HAVE_LATENCY_PROBE
    // Stream-health counters remain session-wide. Full per-frame pipeline
    // telemetry is opt-in while the OSD is hidden to avoid continuous timing
    // and ring-buffer work on battery-powered clients.
    StreamHealthTelemetry::reset();
    if (StreamingPreferences::get()->enablePipelineTelemetryWhileOsdHidden) {
        StreamPipelineTelemetry::start();
    }
    else {
        StreamPipelineTelemetry::clear();
    }
    StreamPipelineTelemetry::setStateChangedCallback(telemetryStateChanged, this);
#endif

    m_Overlays[OverlayType::OverlayDebug].color = {0xD0, 0xD0, 0x00, 0xFF};
    m_Overlays[OverlayType::OverlayDebug].fontSize = 20;

    m_Overlays[OverlayType::OverlayStatusUpdate].color = {0xCC, 0x00, 0x00, 0xFF};
    m_Overlays[OverlayType::OverlayStatusUpdate].fontSize = 36;

    m_Overlays[OverlayType::OverlayImageAdjustments].color = {0xD0, 0xD0, 0x00, 0xFF};
    m_Overlays[OverlayType::OverlayImageAdjustments].fontSize = 20;

    // While TTF will usually not be initialized here, it is valid for that not to
    // be the case, since Session destruction is deferred and could overlap with
    // the lifetime of a new Session object.
    //SDL_assert(TTF_WasInit() == 0);

    if (TTF_Init() != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "TTF_Init() failed: %s",
                    TTF_GetError());
        return;
    }
}

OverlayManager::~OverlayManager()
{
#ifdef HAVE_LATENCY_PROBE
    // LatencyProbe is process-global while OverlayManager is per streaming
    // session. Force cleanup even if an active benchmark deliberately survived
    // hiding the OSD, so no timer/event watch/helper can leak into the next stream.
    StreamPipelineTelemetry::setStateChangedCallback(nullptr, nullptr);
    LatencyProbe::instance().setEnabled(false, true);

    // Stop the async debug-OSD worker before freeing its font or shutting down
    // SDL_ttf. The renderer has already been detached by decoder teardown.
    stopDebugOverlayWorker();
#endif

    for (int i = 0; i < OverlayType::OverlayMax; i++) {
        if (m_Overlays[i].surface != nullptr) {
            SDL_FreeSurface(m_Overlays[i].surface);
        }
        if (m_Overlays[i].font != nullptr) {
            TTF_CloseFont(m_Overlays[i].font);
        }
    }

    TTF_Quit();

    // For similar reasons to the comment in the constructor, this will usually,
    // but not always, deinitialize TTF. In the cases where Session objects overlap
    // in lifetime, there may be an additional reference on TTF for the new Session
    // that means it will not be cleaned up here.
    //SDL_assert(TTF_WasInit() == 0);
}

bool OverlayManager::isOverlayEnabled(OverlayType type)
{
    return m_Overlays[type].enabled;
}

char* OverlayManager::getOverlayText(OverlayType type)
{
    return m_Overlays[type].text;
}

void OverlayManager::updateOverlayText(OverlayType type, const char* text)
{
    SDL_utf8strlcpy(m_Overlays[type].text, text, sizeof(m_Overlays[0].text));
    setOverlayTextUpdated(type);
}

int OverlayManager::getOverlayMaxTextLength()
{
    return sizeof(m_Overlays[0].text);
}

int OverlayManager::getOverlayFontSize(OverlayType type)
{
    return m_Overlays[type].fontSize;
}

SDL_Surface* OverlayManager::getUpdatedOverlaySurface(OverlayType type)
{
    // If a new surface is available, return it. If not, return nullptr.
    // Caller must free the surface on success.
    return (SDL_Surface*)SDL_AtomicSetPtr((void**)&m_Overlays[type].surface, nullptr);
}

#ifdef HAVE_LATENCY_PROBE
void OverlayManager::appendDebugTelemetry(char* text, std::size_t length, std::uint64_t nowUs)
{
    char healthLines[320];
    StreamHealthTelemetry::formatOverlayLines(healthLines, sizeof(healthLines));

    const size_t currentLength = SDL_strlen(text);
    if (currentLength > 0) {
        if (text[currentLength - 1] != '\n') {
            SDL_strlcat(text, "\n", length);
        }
        // Separate Moonlight's original OSD statistics from our added rows.
        SDL_strlcat(text, "-----\n", length);
    }
    SDL_strlcat(text, healthLines, length);

    char latencyLine[512];
    LatencyProbe::instance().formatOverlayLine(latencyLine, sizeof(latencyLine));

    // Keep the input-latency block contiguous. The probe owns the detailed
    // telemetry state because it knows whether we're live, manually frozen, or
    // in a benchmark state, but display that state immediately above the
    // stream-pipeline table below.
    char telemetryStatus[64] = {};
    char* telemetryLine = SDL_strstr(latencyLine, "\nTelemetry: ");
    if (telemetryLine != nullptr) {
        char* statusStart = telemetryLine + SDL_strlen("\nTelemetry: ");
        char* nextLine = SDL_strchr(statusStart, '\n');
        const size_t statusLength = nextLine != nullptr ?
                static_cast<size_t>(nextLine - statusStart) : SDL_strlen(statusStart);
        const size_t copyLength = statusLength < sizeof(telemetryStatus) - 1 ?
                statusLength : sizeof(telemetryStatus) - 1;
        SDL_memcpy(telemetryStatus, statusStart, copyLength);
        telemetryStatus[copyLength] = '\0';

        if (nextLine != nullptr) {
            SDL_memmove(telemetryLine, nextLine, SDL_strlen(nextLine) + 1);
        }
        else {
            *telemetryLine = '\0';
        }
    }

    SDL_strlcat(text, "\n\n", length);
    SDL_strlcat(text, latencyLine, length);

    char pipelineLines[1024];
    StreamPipelineTelemetry::formatOverlayLines(pipelineLines, sizeof(pipelineLines), nowUs);
    if (pipelineLines[0] != '\0') {
        SDL_strlcat(text, "\n\n", length);
        if (telemetryStatus[0] != '\0') {
            SDL_strlcat(text, "Telemetry: ", length);
            SDL_strlcat(text, telemetryStatus, length);
            SDL_strlcat(text, "\n", length);
        }
        SDL_strlcat(text, pipelineLines, length);
    }
}

int OverlayManager::debugOverlayThreadEntry(void* opaque)
{
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
    static_cast<OverlayManager*>(opaque)->debugOverlayThreadProc();
    return 0;
}

bool OverlayManager::ensureDebugOverlayWorker()
{
    std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);

    if (m_DebugOverlayThread != nullptr) {
        return true;
    }
    if (m_FontData.isEmpty()) {
        return false;
    }

    m_DebugOverlayFont = TTF_OpenFontRW(SDL_RWFromConstMem(m_FontData.constData(), m_FontData.size()),
                                        1,
                                        m_Overlays[OverlayType::OverlayDebug].fontSize);
    if (m_DebugOverlayFont == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL async debug overlay font failed to load: %s",
                    TTF_GetError());
        return false;
    }

    m_DebugOverlayStop = false;
    m_DebugOverlayPending = false;
    m_DebugOverlayThread = SDL_CreateThread(debugOverlayThreadEntry,
                                             "Moonlight debug OSD",
                                             this);
    if (m_DebugOverlayThread == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Unable to create async debug overlay thread: %s",
                    SDL_GetError());
        TTF_CloseFont(m_DebugOverlayFont);
        m_DebugOverlayFont = nullptr;
        return false;
    }

    return true;
}

void OverlayManager::stopDebugOverlayWorker()
{
    SDL_Thread* thread = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);
        if (m_DebugOverlayThread == nullptr) {
            return;
        }

        m_DebugOverlayStop = true;
        m_DebugOverlayPending = false;
        m_DebugOverlayEnabled = false;
        ++m_DebugOverlayGeneration;
        thread = m_DebugOverlayThread;
        m_DebugOverlayCondition.notify_all();
    }

    SDL_WaitThread(thread, nullptr);

    {
        std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);
        m_DebugOverlayThread = nullptr;
        m_DebugOverlayStop = false;
    }

    if (m_DebugOverlayFont != nullptr) {
        TTF_CloseFont(m_DebugOverlayFont);
        m_DebugOverlayFont = nullptr;
    }
}

void OverlayManager::setDebugOverlayWorkerEnabled(bool enabled)
{
    if (enabled && !ensureDebugOverlayWorker()) {
        return;
    }

    // Same lock order as publication: disable cannot race an upload/publication.
    std::lock_guard<std::mutex> rendererLock(m_RendererMutex);
    std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);
    m_DebugOverlayReady = false;
    m_DebugOverlayStatePending = false;
    m_DebugImageAdjustmentsPending = false;
    m_DebugOverlayEnabled = enabled;
    m_DebugOverlayPending = false;
    ++m_DebugOverlayGeneration;
    m_DebugOverlayCondition.notify_all();
}

bool OverlayManager::queueDebugOverlayUpdate()
{
    std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);
    if (m_DebugOverlayThread == nullptr ||
            m_DebugOverlayStop ||
            !m_DebugOverlayEnabled) {
        return false;
    }

    // The decoder thread does only a bounded text copy and worker wakeup. If the
    // worker is still processing the previous one-second update, overwrite the
    // pending text so updates coalesce instead of building a queue.
    SDL_utf8strlcpy(m_DebugOverlayPendingText,
                    m_Overlays[OverlayType::OverlayDebug].text,
                    sizeof(m_DebugOverlayPendingText));
    m_DebugOverlayPending = true;
    m_DebugOverlayCondition.notify_one();
    return true;
}

void OverlayManager::telemetryStateChanged(void* opaque)
{
    auto* manager = static_cast<OverlayManager*>(opaque);
    std::lock_guard<std::mutex> lock(manager->m_DebugOverlayMutex);
    if (manager->m_DebugOverlayEnabled) {
        manager->m_DebugOverlayStatePending = true;
        ++manager->m_DebugOverlayGeneration;
        manager->m_DebugOverlayCondition.notify_one();
    }
}

bool OverlayManager::publishDebugOverlaySurfaces(SDL_Surface* text, SDL_Surface* graph,
                                                std::uint64_t generation,
                                                std::uint64_t revision)
{
    SurfacePtr textOwner(text, SDL_FreeSurface);
    SurfacePtr graphOwner(graph, SDL_FreeSurface);
    std::lock_guard<std::mutex> rendererLock(m_RendererMutex);
    {
        std::lock_guard<std::mutex> workerLock(m_DebugOverlayMutex);
        if (m_DebugOverlayStop || !m_DebugOverlayEnabled ||
                generation != m_DebugOverlayGeneration ||
                revision != StreamPipelineTelemetry::displayRevision() ||
                m_Renderer == nullptr) {
            return false;
        }
    }

    bool published = true;
    if (m_Renderer->supportsDebugGraph()) {
        published = m_Renderer->updateDebugOverlay(textOwner.release(), graphOwner.release());
    }
    else {
        // Other Linux renderers retain their single, low-rate debug surface.
        SDL_Surface* combined = combineDebugOverlaySurfaces(textOwner.release(), graphOwner.release());
        SDL_Surface* old = (SDL_Surface*)SDL_AtomicSetPtr(
                (void**)&m_Overlays[OverlayDebug].surface, combined);
        m_Renderer->notifyOverlayUpdated(OverlayDebug);
        SDL_FreeSurface(old);
    }
    {
        std::lock_guard<std::mutex> workerLock(m_DebugOverlayMutex);
        if (generation == m_DebugOverlayGeneration) {
            m_DebugOverlayReady = published;
        }
    }
    return published;
}

void OverlayManager::debugOverlayThreadProc()
{
    using Clock = std::chrono::steady_clock;
    constexpr auto graphInterval = std::chrono::milliseconds(50);
    auto nextGraph = Clock::time_point::min();
    bool graphLive = false;
    std::uint64_t lastRevision = ~std::uint64_t(0);
    std::uint64_t cacheGeneration = ~std::uint64_t(0);
    StreamPipelineTelemetry::GraphSnapshot graphs;
    GraphCache cache;
    char frozenText[sizeof(m_DebugOverlayPendingText)] = {};
    std::uint64_t frozenTextRevision = ~std::uint64_t(0);

    for (;;) {
        char text[sizeof(m_DebugOverlayPendingText)];
        std::uint64_t generation;
        bool textUpdate;
        bool imageAdjustmentsUpdate;
        bool split;
        bool ready;
        {
            std::unique_lock<std::mutex> lock(m_DebugOverlayMutex);
            const auto waitGeneration = m_DebugOverlayGeneration;
            const auto workPending = [this, waitGeneration]() {
                return m_DebugOverlayStop || m_DebugOverlayGeneration != waitGeneration ||
                        (m_DebugOverlayEnabled && m_DebugOverlayAttached &&
                         (m_DebugOverlayPending || m_DebugOverlayStatePending));
            };
            if (m_DebugOverlayEnabled && m_DebugOverlayAttached &&
                    m_DebugOverlayReady && m_DebugOverlaySplit && graphLive) {
                m_DebugOverlayCondition.wait_until(lock, nextGraph, workPending);
            }
            else {
                m_DebugOverlayCondition.wait(lock, workPending);
            }
            if (m_DebugOverlayStop) {
                return;
            }
            if (!m_DebugOverlayEnabled || !m_DebugOverlayAttached) {
                continue;
            }
            if (!m_DebugOverlayPending && !m_DebugOverlayStatePending && !m_DebugOverlayReady) {
                // Enable invalidates the old surface before benchmark visibility
                // is updated. Wait for its explicit first-text request.
                continue;
            }
            imageAdjustmentsUpdate = m_DebugImageAdjustmentsPending;
            textUpdate = m_DebugOverlayPending || m_DebugOverlayStatePending ||
                    imageAdjustmentsUpdate || !m_DebugOverlayReady;
            m_DebugImageAdjustmentsPending = false;
            ready = m_DebugOverlayReady;
            split = m_DebugOverlaySplit;
            generation = m_DebugOverlayGeneration;
            SDL_utf8strlcpy(text, m_DebugOverlayPendingText, sizeof(text));
            m_DebugOverlayPending = false;
            m_DebugOverlayStatePending = false;
        }

        const std::uint64_t revision = StreamPipelineTelemetry::displayRevision();
        if (revision & 1) {
            // The control-plane callback will wake us when the transition ends.
            graphLive = false;
            continue;
        }
        const bool live = StreamPipelineTelemetry::isActiveFast();
        const bool stateChanged = revision != lastRevision;
        const bool reopened = generation != cacheGeneration;
        if (reopened) {
            cache.background.reset();
        }
        if (!live && !stateChanged && !reopened && ready &&
                !imageAdjustmentsUpdate) {
            // Preserve frozen benchmark telemetry. Only an explicit image
            // adjustment edit is allowed to redraw its separate control section.
            graphLive = false;
            continue;
        }
        const bool graphUpdate = !ready || !split || stateChanged || reopened ||
                (live && Clock::now() >= nextGraph);
        if (!textUpdate && !graphUpdate) {
            continue;
        }
        const std::uint64_t nowUs = StreamPipelineTelemetry::snapshotTimeUs();
        if (graphUpdate) {
            if (live || stateChanged) {
                graphs = StreamPipelineTelemetry::graphSnapshot(nowUs);
            }
        }
        SurfacePtr textSurface(nullptr, SDL_FreeSurface);
        if (textUpdate) {
            if (!live && frozenTextRevision == revision) {
                SDL_utf8strlcpy(text, frozenText, sizeof(text));
            }
            else {
                appendDebugTelemetry(text, sizeof(text), nowUs);
                if (!live) {
                    SDL_utf8strlcpy(frozenText, text, sizeof(frozenText));
                    frozenTextRevision = revision;
                }
            }
            appendMainImageAdjustments(text, sizeof(text));
            textSurface.reset(RenderTextOutlinedWrapped(m_DebugOverlayFont, text,
                    m_Overlays[OverlayDebug].color, {0, 0, 0, 255}, 4, 0));
            if (!textSurface) {
                graphLive = false;
                continue;
            }
        }
        SurfacePtr graphSurface(nullptr, SDL_FreeSurface);
        if (graphUpdate) {
            graphSurface.reset(renderTelemetryGraphs(m_DebugOverlayFont,
                    m_Overlays[OverlayDebug].color, graphs, cache));
            if (!graphSurface) {
                graphLive = false;
                continue;
            }
        }
        // A reset/freeze during snapshot or rasterization invalidates the whole
        // pair. Publication rechecks both control revision and renderer generation.
        const bool published = publishDebugOverlaySurfaces(textSurface.release(),
                graphSurface.release(), generation, revision);
        if (published) {
            lastRevision = revision;
            cacheGeneration = generation;
        }
        graphLive = published && live;
        if (graphUpdate) {
            // Completion-relative deadline: never queue or catch up missed ticks.
            nextGraph = Clock::now() + graphInterval;
        }
    }
}
#endif

void OverlayManager::setOverlayTextUpdated(OverlayType type)
{
#ifdef HAVE_LATENCY_PROBE
    // Keep debug OSD updates off the decoder thread in active, idle, and frozen
    // states. The worker keeps only the newest pending one-second update.
    if (type == OverlayType::OverlayDebug && m_Overlays[type].enabled) {
        if (queueDebugOverlayUpdate()) {
            return;
        }

        // Worker failure must not move telemetry/rasterization onto the decoder.
        return;
    }
#endif

    // Only update the overlay state if it's enabled. If it's not enabled,
    // the renderer has already been notified by setOverlayState().
    if (m_Overlays[type].enabled) {
        notifyOverlayUpdated(type);
    }
}

void OverlayManager::imageAdjustmentsChanged()
{
#ifdef HAVE_LATENCY_PROBE
    // The debug OSD has its own rasterization worker. Request a fresh text
    // surface without copying decoder stats or disturbing frozen telemetry.
    std::lock_guard<std::mutex> lock(m_DebugOverlayMutex);
    if (m_DebugOverlayThread != nullptr && m_DebugOverlayEnabled &&
            !m_DebugOverlayStop) {
        m_DebugImageAdjustmentsPending = true;
        m_DebugOverlayStatePending = true;
        m_DebugOverlayCondition.notify_one();
    }
#else
    setOverlayTextUpdated(OverlayDebug);
#endif
}

void OverlayManager::setOverlayState(OverlayType type, bool enabled)
{
    bool stateChanged = m_Overlays[type].enabled != enabled;

    m_Overlays[type].enabled = enabled;

    if (type == OverlayDebug && !enabled && stateChanged &&
            ImageAdjustments::isMainOsdEditing()) {
        // This also handles keyboard-driven OSD closure: controller events
        // must immediately stop being intercepted and settings must persist.
        ImageAdjustments::setMainOsdEditing(false);
        const auto state = ImageAdjustments::snapshot();
        auto* prefs = StreamingPreferences::get();
        prefs->imageSharpening = state.sharpening;
        prefs->imageSaturation = state.saturation;
        prefs->imageFiltersEnabled = state.enabled;
        prefs->saveImageAdjustments();
    }

#ifdef HAVE_LATENCY_PROBE
    if (type == OverlayType::OverlayDebug && stateChanged) {
        const bool collectWhileHidden =
                StreamingPreferences::get()->enablePipelineTelemetryWhileOsdHidden;
        LatencyProbe& probe = LatencyProbe::instance();

        if (enabled) {
            Session* session = Session::get();
            LatencyBenchmarkControl::configure(session != nullptr ? session->getComputer() : nullptr);

            // Update OSD visibility first, then inspect benchmark state. A benchmark
            // stopped while the OSD was hidden deliberately leaves both the input
            // benchmark and pipeline telemetry frozen. Reopening the OSD must show
            // that frozen snapshot rather than restarting collection.
            probe.setEnabled(true);
            const bool benchmarkInProgress = probe.benchmarkInProgress();
            const bool frozenBenchmark = probe.hasFrozenBenchmarkResults();

            if (benchmarkInProgress) {
                // Benchmark collection has priority over the hidden-telemetry
                // preference. It must remain live regardless of OSD visibility.
                if (!StreamPipelineTelemetry::isActiveFast()) {
                    StreamPipelineTelemetry::resume();
                }
            }
            else if (!frozenBenchmark &&
                     !StreamPipelineTelemetry::isActiveFast()) {
                // Ordinary visible OSD telemetry starts a fresh window. Frozen
                // benchmark results are intentionally preserved until OSD hide.
                StreamPipelineTelemetry::start();
            }

            setDebugOverlayWorkerEnabled(true);
        }
        else {
            setDebugOverlayWorkerEnabled(false);

            // During a running benchmark, setEnabled(false) intentionally keeps
            // the probe alive so B and video sampling continue while hidden.
            // Do not let the ordinary hidden-telemetry preference stop collection.
            probe.setEnabled(false);
            const bool benchmarkInProgress = probe.benchmarkInProgress();

            if (benchmarkInProgress) {
                if (!StreamPipelineTelemetry::isActiveFast()) {
                    StreamPipelineTelemetry::resume();
                }
            }
            else if (collectWhileHidden) {
                // Hiding the OSD dismisses any frozen benchmark/manual snapshot.
                // With hidden collection enabled, this exactly preserves the old
                // continuous-telemetry transition: restart only if currently frozen.
                if (!StreamPipelineTelemetry::isActiveFast()) {
                    StreamPipelineTelemetry::start();
                }
            }
            else if (StreamPipelineTelemetry::isActiveFast()) {
                // No benchmark is running and hidden collection is disabled.
                StreamPipelineTelemetry::stop();
            }
        }
    }
#endif

    if (stateChanged) {
        if (!enabled) {
            // Set the text to empty string on disable
            m_Overlays[type].text[0] = 0;
        }

#ifdef HAVE_LATENCY_PROBE
        // On debug-OSD enable, let the async worker build and publish the first
        // complete text+graph surface. Rendering synchronously here can expose a
        // graph-only surface because graph history exists before telemetry text
        // has been appended. Queueing it atomically makes both appear together.
        if (type == OverlayType::OverlayDebug && enabled) {
            queueDebugOverlayUpdate();
            return;
        }
#endif

        notifyOverlayUpdated(type);
    }
}

SDL_Color OverlayManager::getOverlayColor(OverlayType type)
{
    return m_Overlays[type].color;
}

void OverlayManager::setOverlayRenderer(IOverlayRenderer* renderer)
{
    // The async debug worker may be inside notifyOverlayUpdated(). Decoder reset
    // detaches the renderer here before deleting it, so serialize the pointer
    // change with worker callbacks to make that lifetime guarantee explicit.
    std::lock_guard<std::mutex> lock(m_RendererMutex);
    m_Renderer = renderer;
#ifdef HAVE_LATENCY_PROBE
    std::lock_guard<std::mutex> workerLock(m_DebugOverlayMutex);
    m_DebugOverlayAttached = renderer != nullptr;
    m_DebugOverlaySplit = renderer != nullptr && renderer->supportsDebugGraph();
    m_DebugOverlayReady = false;
    m_DebugOverlayStatePending = m_DebugOverlayEnabled;
    ++m_DebugOverlayGeneration;
    m_DebugOverlayCondition.notify_one();
#endif
}

void OverlayManager::publishOverlaySurface(OverlayType type, SDL_Surface* newSurface)
{
    SDL_Surface* oldSurface = nullptr;
    bool published = false;
    {
        std::lock_guard<std::mutex> lock(m_RendererMutex);
        if (m_Renderer != nullptr) {
            oldSurface = (SDL_Surface*)SDL_AtomicSetPtr(
                (void**)&m_Overlays[type].surface,
                newSurface);
            m_Renderer->notifyOverlayUpdated(type);
            published = true;
        }
    }

    if (!published && newSurface != nullptr) {
        SDL_FreeSurface(newSurface);
    }
    if (oldSurface != nullptr) {
        SDL_FreeSurface(oldSurface);
    }
}

void OverlayManager::notifyOverlayUpdated(OverlayType type)
{
    {
        std::lock_guard<std::mutex> lock(m_RendererMutex);
        if (m_Renderer == nullptr) {
            return;
        }
    }

    // Construct the required font to render the overlay
    if (m_Overlays[type].font == nullptr) {
        if (m_FontData.isEmpty()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL overlay font failed to load");
            return;
        }

        // m_FontData must stay around until the font is closed
        m_Overlays[type].font = TTF_OpenFontRW(SDL_RWFromConstMem(m_FontData.constData(), m_FontData.size()),
                                               1,
                                               m_Overlays[type].fontSize);
        if (m_Overlays[type].font == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "TTF_OpenFont() failed: %s",
                        TTF_GetError());

            // Can't proceed without a font
            return;
        }
    }

    SDL_Surface* newSurface = nullptr;
    if (m_Overlays[type].enabled) {
        // The _Wrapped variant is required for line breaks to work. The telemetry
        // debug OSD uses wrapLength 0 so SDL_ttf sizes the surface to the actual
        // longest line instead of padding multiline text to 2048 pixels. This
        // keeps the graph panel adjacent to the visible text rather than off-screen.
        int wrapWidth = 2048;
#ifdef HAVE_LATENCY_PROBE
        if (type == OverlayType::OverlayDebug) {
            wrapWidth = 0;
        }
#endif
        if (type == OverlayType::OverlayImageAdjustments) {
            // Keep this compact multiline OSD at its natural width instead of
            // allocating a 2048-pixel-wide wrapped surface.
            wrapWidth = 0;
        }
        const char* overlayText = m_Overlays[type].text;
#ifndef HAVE_LATENCY_PROBE
        char combinedDebugText[4096];
        if (type == OverlayDebug) {
            SDL_utf8strlcpy(combinedDebugText, overlayText, sizeof(combinedDebugText));
            appendMainImageAdjustments(combinedDebugText, sizeof(combinedDebugText));
            overlayText = combinedDebugText;
        }
#endif
        newSurface = RenderTextOutlinedWrapped(m_Overlays[type].font,
                                               overlayText,
                                               m_Overlays[type].color,
                                               {0, 0, 0, 255},
                                               4,
                                               wrapWidth);
    }

    publishOverlaySurface(type, newSurface);
}

SDL_Surface* OverlayManager::RenderTextOutlinedWrapped(TTF_Font* font, const char* text, SDL_Color textColor, SDL_Color outlineColor, int outlineWidth, int wrapWidth) {
    if (text == nullptr || text[0] == '\0') {
        return nullptr;
    }

    int oldOutline = TTF_GetFontOutline(font);
    TTF_SetFontOutline(font, outlineWidth);

    // Verify that the string won't require wrapping (which could cause the outline and the text
    // to diverge due to different wrapping positions). With wrapWidth 0, SDL_ttf is newline-aware
    // but does not wrap by width, so this check is unnecessary.
    //
    // FIXME: We do this rather than just disabling wrapping entirely (wrapWidth = 0) because we
    // need further testing to ensure that all renderers can handle non-NPOT overlay textures.
    if (wrapWidth > 0) {
        for (const QString& line : QString(text).split('\n')) {
            int extent, count;
            if (TTF_MeasureUTF8(font, line.toUtf8(), wrapWidth, &extent, &count) == 0 && count < line.size()) {
                // If it requires wrapping, render it without the outline
                TTF_SetFontOutline(font, oldOutline);
                return TTF_RenderUTF8_Blended_Wrapped(font, text, textColor, wrapWidth);
            }
        }
    }

    // Draw text twice, but outline is a bit bigger
    auto outlineSurface = TTF_RenderUTF8_Blended_Wrapped(font, text, outlineColor, wrapWidth);
    TTF_SetFontOutline(font, 0);
    auto textSurface = TTF_RenderUTF8_Blended_Wrapped(font, text, textColor, wrapWidth);
    TTF_SetFontOutline(font, oldOutline);

    if (outlineSurface == nullptr || textSurface == nullptr) {
        SDL_FreeSurface(outlineSurface);
        SDL_FreeSurface(textSurface);
        return nullptr;
    }

    // Merge the texts
    SDL_Rect dst = { outlineWidth, outlineWidth, textSurface->w, textSurface->h };
    SDL_BlitSurface(textSurface, nullptr, outlineSurface, &dst);

    SDL_FreeSurface(textSurface);
    return outlineSurface;
}
