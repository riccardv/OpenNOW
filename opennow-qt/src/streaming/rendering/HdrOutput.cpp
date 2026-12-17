#include "streaming/rendering/HdrOutput.h"
#include "streaming/rendering/HdrOutputPass.h"
#include "streaming/rendering/HdrSwapChainRecovery.h"
#include "streaming/rendering/WaylandHdrOutput.h"
#if defined(Q_OS_MACOS)
#include "streaming/rendering/MetalHdrOutput.h"
#endif

#include <QQuickWindow>
#include <QQuickRenderTarget>
#include <QScreen>
#include <private/qquickwindow_p.h>
#include <rhi/qrhi.h>
#include <cmath>
#include <memory>

std::atomic<int> HdrOutput::s_mode{0};
std::atomic<float> HdrOutput::s_whiteNits{203.0f};
std::atomic<bool> HdrOutput::s_supported{false};
std::atomic<bool> HdrOutput::s_hdrContent{false};

HdrOutput::HdrOutput(QObject *parent) : QObject(parent)
{
    m_waylandOutput = std::make_unique<WaylandHdrOutput>();
    connect(m_waylandOutput.get(), &WaylandHdrOutput::changed, this, [this] {
        const auto outputState = m_waylandOutput->state();
        const bool outputSupported = outputState.ready && outputState.supported;
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
        if (outputSupported && !m_probeTimer.isActive()) m_probeTimer.start();
        else if (!outputSupported) m_probeTimer.stop();
#endif
        if ((!outputState.ready && m_ready) || (!outputSupported && m_supported)) {
            qInfo("HDR output capability withdrawn: wayland-ready=%d output-supported=%d "
                  "scrgb=%d hdr10=%d",
                  outputState.ready, outputState.supported,
                  outputState.supportsScRgb, outputState.supportsHdr10);
            m_ready = outputState.ready;
            m_supported = false;
            s_supported.store(false);
            emit changed();
        }
        m_probeRequested.store(true);
        if (m_window) m_window->update();
    });
    m_probeTimer.setInterval(1500);
    connect(&m_probeTimer, &QTimer::timeout, this, [this] {
        m_probeRequested.store(true);
        if (m_window && m_window->isVisible()) m_window->update();
    });
}

HdrOutput::~HdrOutput() = default;

void HdrOutput::attach(QQuickWindow *window)
{
    if (!window || m_window) return;
    const auto api = window->rendererInterface()->graphicsApi();
    if (api != QSGRendererInterface::Direct3D11 && api != QSGRendererInterface::Vulkan
            && api != QSGRendererInterface::Metal) {
        m_ready = true;
        emit changed();
        return;
    }
    m_window = window;
    m_waylandOutput->attach(window);
    connect(window, &QQuickWindow::beforeFrameBegin, this,
            &HdrOutput::updateOutput, Qt::DirectConnection);
    connect(window, &QQuickWindow::sceneGraphInvalidated, this, [this] {
        qInfo("HDR output: Qt scene graph invalidated");
        m_probeRequested.store(true);
        m_chromeSynchronized = false;
        m_window->setRenderTarget({});
        QQuickWindowPrivate::get(m_window)->redirect.commandBuffer = nullptr;
        m_outputPass.reset();
        publish({}, false);
    }, Qt::DirectConnection);
    connect(window, &QQuickWindow::beforeSynchronizing, this, [this] {
        if (m_outputPass) {
            auto *d = QQuickWindowPrivate::get(m_window);
            d->redirect.commandBuffer = d->swapchain->currentFrameCommandBuffer();
        }
    }, Qt::DirectConnection);
    connect(window, &QQuickWindow::afterRendering, this, [this] {
        if (m_outputPass) m_outputPass->record(QQuickWindowPrivate::get(m_window)->swapchain);
    }, Qt::DirectConnection);
    connect(window, &QQuickWindow::afterSynchronizing, this, [this] {
        if (!m_chromeSynchronized && m_chromeGuiReady.load()) {
            m_chromeSynchronized = true;
            m_probeRequested.store(true);
            QMetaObject::invokeMethod(m_window, &QQuickWindow::update, Qt::QueuedConnection);
        }
    }, Qt::DirectConnection);
    connect(window, &QWindow::screenChanged, this, [this] {
        const bool wasSupported = m_supported;
        m_supported = false;
        if (wasSupported && !m_display.available) emit changed();
        invalidateDisplay();
    });
#if defined(Q_OS_WIN)
    connect(window, &QWindow::xChanged, this, &HdrOutput::invalidateDisplay);
    connect(window, &QWindow::yChanged, this, &HdrOutput::invalidateDisplay);
    connect(window, &QWindow::widthChanged, this, &HdrOutput::invalidateDisplay);
    connect(window, &QWindow::heightChanged, this, &HdrOutput::invalidateDisplay);
#endif
#if !defined(Q_OS_LINUX) && !defined(Q_OS_FREEBSD)
    m_probeTimer.start();
#endif
}

void HdrOutput::invalidateDisplay()
{
    const bool changed = m_display.available;
    m_display = {};
    if (changed) emit this->changed();
    m_probeRequested.store(true);
    if (m_window) m_window->update();
}

HdrOutput::State HdrOutput::renderState()
{
    return {s_mode.load(), s_whiteNits.load(), s_supported.load()};
}

QString HdrOutput::status() const
{
    if (!m_ready) return tr("Checking HDR output…");
    return m_supported ? tr("HDR output ready. Applies to the next stream.")
                       : tr("HDR unavailable on this display. Enable HDR in your operating system and use a supported GPU and compositor.");
}

void HdrOutput::publish(State state, bool ready)
{
    const int previousMode = s_mode.exchange(state.mode);
    const bool previousSupported = s_supported.exchange(state.supported);
    s_whiteNits.store(state.whiteNits);
    if (previousMode != state.mode || previousSupported != state.supported)
        qInfo("HDR render state changed: mode=%d output-mode=%d supported=%d ready=%d",
              state.mode, state.outputMode, state.supported, ready);
    QMetaObject::invokeMethod(this, [this, state, ready]() mutable {
        const auto wayland = m_waylandOutput->state();
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
        ready = ready && wayland.ready;
        state.supported = ready && state.supported && wayland.supported;
#endif
        DisplayData next;
        if (ready && wayland.supported && wayland.targetLuminanceProvided) {
            next.available = true;
            next.minimumNits = double(wayland.targetMinimumNits);
            next.maximumNits = double(wayland.targetMaximumNits);
        }
#if defined(Q_OS_WIN)
        const auto windows = state.supported ? activeWindowsHdrDisplay(m_window) : std::nullopt;
        if (windows) {
            next.available = true;
            next.minimumNits = windows->minimumNits;
            next.maximumNits = windows->maximumNits;
            next.maximumFullFrameNits = windows->maximumFullFrameNits;
            next.chromaticity = windows->chromaticity;
        }
#endif
        const bool displayChanged = next != m_display;
        m_display = next;
        if (m_ready == ready && m_supported == state.supported
            && m_mode == state.outputMode && !displayChanged) return;
        m_ready = ready;
        m_supported = state.supported;
        m_mode = state.outputMode;
        emit changed();
    }, Qt::QueuedConnection);
}

HdrOutput::DisplayData HdrOutput::displayData() const
{
    if (!m_supported) return {};
    return m_display;
}

void HdrOutput::requestChrome(bool required)
{
    if (!required) m_chromeGuiReady.store(false);
    QMetaObject::invokeMethod(this, [this, required] {
        if (m_chromeRequired != required) {
            m_chromeRequired = required;
            emit changed();
        }
        m_chromeGuiReady.store(required);
        if (m_window) m_window->update();
    }, Qt::QueuedConnection);
}

void HdrOutput::updateOutput()
{
    if (!m_window) return;
    const bool hdrContent = s_hdrContent.load();
    const bool probe = m_probeRequested.exchange(false) || hdrContent != m_hdrContent;
    m_hdrContent = hdrContent;
    auto *d = QQuickWindowPrivate::get(m_window);
    auto *sc = d->swapchain;
    if (!sc || !d->rhi) {
        m_probeRequested.store(true);
        publish({}, false);
        return;
    }
    const auto waylandOutput = m_waylandOutput->state();
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
    if (!waylandOutput.ready) {
        m_probeRequested.store(true);
        publish({}, false);
        return;
    }
#endif
    if (m_outputPass) {
        d->redirect.commandBuffer = sc->currentFrameCommandBuffer();
        auto target = m_window->renderTarget();
        if (target.devicePixelRatio() != m_window->devicePixelRatio()) {
            target.setDevicePixelRatio(m_window->devicePixelRatio());
            m_window->setRenderTarget(target);
        }
    }
    if (!probe && d->hasActiveSwapchain && d->hasRenderableSwapchain
            && (sc->format() != QRhiSwapChain::HDR10
                || (m_outputPass && m_outputPass->matches(d->rhi, sc)))) return;
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
    const bool platformReady = m_waylandOutput->state().supported;
    constexpr bool wayland = true;
#else
    const bool platformReady = true;
    constexpr bool wayland = false;
#endif
    const bool outputReady = platformReady && (d->rhi->backend() == QRhi::D3D11
        || d->rhi->backend() == QRhi::Vulkan || d->rhi->backend() == QRhi::Metal);
    // KWin can clamp scRGB highlights to SDR white. Prefer absolute PQ on Wayland.
    const bool linear = outputReady && sc->isFormatSupported(QRhiSwapChain::HDRExtendedSrgbLinear);
    const bool hdr10 = outputReady && (wayland || !linear) && sc->isFormatSupported(QRhiSwapChain::HDR10);
    const auto capable = preferredHdrSwapChainFormat(outputReady, linear, hdr10, wayland);
    const bool hdrAvailable = capable != QRhiSwapChain::SDR;
    // Keep the library in SDR while allowing the client to request HDR video.
    const auto desired = desiredHdrSwapChainFormat(capable, wayland, hdrContent);
    if (desired != QRhiSwapChain::SDR && !m_chromeSynchronized) {
        requestChrome(true);
        m_probeRequested.store(true);
        return;
    }
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
    const auto surfaceColorSpace = desired == QRhiSwapChain::HDR10
        ? WaylandHdrOutput::SurfaceColorSpace::Hdr10
        : desired == QRhiSwapChain::SDR ? WaylandHdrOutput::SurfaceColorSpace::Sdr
                                       : WaylandHdrOutput::SurfaceColorSpace::ScRgb;
    m_waylandOutput->requestSurfaceColorSpace(surfaceColorSpace);
    if (!m_waylandOutput->surfaceColorSpaceReady(surfaceColorSpace)) {
        if (m_waylandOutput->surfaceColorSpaceFailed(surfaceColorSpace)) {
            qWarning("Wayland HDR surface color-space setup failed; falling back to SDR.");
            m_waylandOutput->requestSurfaceColorSpace(WaylandHdrOutput::SurfaceColorSpace::Sdr);
            if (!m_waylandOutput->surfaceColorSpaceReady(WaylandHdrOutput::SurfaceColorSpace::Sdr)) {
                m_probeRequested.store(true);
                return;
            }
            desired = QRhiSwapChain::SDR;
        } else {
            m_probeRequested.store(true);
            return;
        }
    }
#endif
    const bool hdrAvailable = desired != QRhiSwapChain::SDR;
    const auto changeFormat = [&](QRhiSwapChain::Format format) {
        d->rhi->finish();
        m_window->setRenderTarget({});
        d->redirect.commandBuffer = nullptr;
        m_outputPass.reset();
        auto *previousPass = d->rpDescForSwapchain;
        QRhiRenderPassDescriptor *nextPass = nullptr;
        const auto result = createHdrSwapChainWithSdrFallback(format, [&](auto attempt) {
            destroyHdrSwapChainPreservingProxy(*sc);
            delete nextPass;
            nextPass = nullptr;
            sc->setFormat(attempt);
            nextPass = sc->newCompatibleRenderPassDescriptor();
            if (!nextPass) return false;
            sc->setRenderPassDescriptor(nextPass);
            if (!sc->createOrResize()) return false;
#if defined(Q_OS_MACOS)
            if (d->rhi->backend() == QRhi::Metal && attempt == QRhiSwapChain::SDR
                    && !resetMetalSdrOutput(m_window, sc->proxyData())) {
                qWarning("Metal SDR recovery could not restore the output layer color space.");
                m_probeRequested.store(true);
            }
#endif
            return true;
        });
        if (!result.created || result.format != format) {
            qWarning("HDR output format change failed; recovery format=%d %s.",
                int(result.format), result.created ? "active" : "unavailable");
        }
        if (nextPass) {
            d->rpDescForSwapchain = nextPass;
            delete previousPass;
        } else {
            sc->setRenderPassDescriptor(previousPass);
        }
        d->hasActiveSwapchain = result.created;
        d->hasRenderableSwapchain = result.created;
        d->swapchainJustBecameRenderable = !result.created;
    };
    if (desired != sc->format() || !d->hasActiveSwapchain || !d->hasRenderableSwapchain) {
        qInfo("HDR swapchain format transition: current=%d desired=%d backend=%d "
              "output-ready=%d wayland-supported=%d scrgb=%d hdr10=%d active=%d renderable=%d",
              int(sc->format()), int(desired), int(d->rhi->backend()), outputReady,
              waylandOutput.supported, surfaceScRgbSupported, surfaceHdr10Supported,
              d->hasActiveSwapchain, d->hasRenderableSwapchain);
        changeFormat(desired);
    }
#if defined(Q_OS_MACOS)
    else if (d->rhi->backend() == QRhi::Metal && desired == QRhiSwapChain::SDR
            && !resetMetalSdrOutput(m_window, sc->proxyData())) {
        m_probeRequested.store(true);
        publish({});
        return;
    }
#endif
    if (sc->format() == QRhiSwapChain::HDR10 && d->hasActiveSwapchain && d->hasRenderableSwapchain) {
        if (!m_outputPass || !m_outputPass->matches(d->rhi, sc)) {
            d->rhi->finish();
            m_window->setRenderTarget({});
            m_outputPass.reset();
            auto pass = std::make_unique<HdrOutputPass>();
            if (pass->initialize(d->rhi, sc)) {
                auto target = QQuickRenderTarget::fromRhiRenderTarget(pass->target());
                target.setDevicePixelRatio(m_window->devicePixelRatio());
                m_window->setRenderTarget(target);
                d->redirect.commandBuffer = sc->currentFrameCommandBuffer();
                m_outputPass = std::move(pass);
            } else {
                d->redirect.commandBuffer = nullptr;
                changeFormat(QRhiSwapChain::SDR);
                qWarning("HDR10 linear composition resources unavailable; using SDR output.");
            }
        }
    } else if (m_outputPass) {
        d->rhi->finish();
        m_window->setRenderTarget({});
        d->redirect.commandBuffer = nullptr;
        m_outputPass.reset();
    }
    State state;
    const auto info = sc->hdrInfo();
    state.outputMode = sc->format() == QRhiSwapChain::HDRExtendedSrgbLinear
        ? (info.luminanceBehavior == QRhiSwapChainHdrInfo::DisplayReferred
            ? LinearDisplayReferred : LinearScRgb)
        : sc->format() == QRhiSwapChain::HDR10 ? Hdr10 : Sdr;
    state.mode = state.outputMode == Hdr10 ? LinearScRgb : state.outputMode;
    state.supported = hdrAvailable && sc->format() == desired
        && (desired == QRhiSwapChain::SDR
            || (state.mode != Sdr && (state.outputMode != 2 || bool(m_outputPass))))
        && d->hasActiveSwapchain && d->hasRenderableSwapchain;
    if (desired != QRhiSwapChain::SDR
            && info.limitsType == QRhiSwapChainHdrInfo::ColorComponentValue)
        state.supported = state.supported
            && std::isfinite(info.limits.colorComponentValue.maxColorComponentValue)
            && info.limits.colorComponentValue.maxColorComponentValue > 1.0f;
    if (!d->hasActiveSwapchain || !d->hasRenderableSwapchain)
        m_probeRequested.store(true);
    if (state.mode == 0) {
        m_chromeSynchronized = false;
        requestChrome(false);
    }
    if (info.luminanceBehavior == QRhiSwapChainHdrInfo::SceneReferred
            && std::isfinite(info.sdrWhiteLevel) && info.sdrWhiteLevel >= 80.0f
            && info.sdrWhiteLevel <= 500.0f)
        state.whiteNits = info.sdrWhiteLevel;
    // KWin maps the surface reference white to the configured output brightness.
    publish(state);
}
