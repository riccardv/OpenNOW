#include "streaming/rendering/WaylandHdrOutput.h"

#include <QGuiApplication>
#include <QMutex>
#include <QMutexLocker>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QScreen>
#include <QThread>
#include <QTimer>
#include <QWindow>
#include <atomic>
#include <cmath>
#include <vector>

#ifdef OPENNOW_WAYLAND_HDR
#include <QtGui/qguiapplication_platform.h>
#include <qpa/qplatformnativeinterface.h>
#include <unistd.h>
#include <wayland-client.h>
#include "color-management-v1-client-protocol.h"
#endif

struct WaylandHdrOutput::Private
{
    WaylandHdrOutput *q = nullptr;
    QPointer<QWindow> window;
    QPointer<QScreen> observedScreen;
    std::vector<QMetaObject::Connection> windowConnections;
    std::vector<QMetaObject::Connection> screenConnections;
    mutable QMutex mutex;
    State snapshot;
    quint64 generation = 0;
    bool queued = false;
    bool surfaceAlive = false;
    std::atomic<int> requestedSurfaceColorSpace{int(SurfaceColorSpace::Sdr)};
    std::atomic<int> appliedSurfaceColorSpace{int(SurfaceColorSpace::Sdr)};
    std::atomic<int> failedSurfaceColorSpace{-1};
    // Vulkan WSI drivers that expose HDR swapchain color spaces on Wayland (NVIDIA, Mesa)
    // create their own wp_color_management_surface_v1. The protocol allows one per
    // wl_surface, so a second one from OpenNOW is a fatal protocol error. Only tag the
    // surface ourselves when explicitly requested for a WSI that does not do it.
    const bool tagSurface = qEnvironmentVariableIntValue("OPENNOW_WAYLAND_TAG_SURFACE") == 1;
    QByteArray lastDecision;

    // Logs only when the decision changes; refresh() runs on every window move/resize.
    void logDecision(const QByteArray &decision)
    {
        if (decision == lastDecision) return;
        lastDecision = decision;
        qInfo("Wayland HDR: %s", decision.constData());
    }

    void invalidate(const char *reason)
    {
        bool wasSupported = false;
        {
            QMutexLocker lock(&mutex);
            wasSupported = snapshot.supported;
        }
        if (wasSupported)
            qInfo("Wayland HDR: invalidating supported output state (%s)", reason);
        observedScreen = eligibleScreen();
        ++generation;
        q->publish({});
        schedule();
    }

    void windowGeometryChanged()
    {
        if (eligibleScreen() != observedScreen)
            invalidate("window target screen or eligibility changed");
    }

    void schedule()
    {
        if (queued) return;
        queued = true;
        QTimer::singleShot(0, q, [this] {
            queued = false;
            refresh();
        });
    }

    QScreen *eligibleScreen() const
    {
        if (!window || !surfaceAlive || !window->isVisible()) return nullptr;
        auto *screen = window->screen();
        const QRect frame = window->frameGeometry();
        if (!screen || !frameFitsScreen(frame, screen->geometry())) return nullptr;
        if (!QGuiApplication::screens().contains(screen)) return nullptr;
        return screen;
    }

    void watchScreens()
    {
        for (const auto &connection : screenConnections) QObject::disconnect(connection);
        screenConnections.clear();
        for (auto *screen : QGuiApplication::screens()) {
            screenConnections.push_back(QObject::connect(screen, &QScreen::geometryChanged,
                q, [this] { invalidate("screen geometry changed"); }));
            screenConnections.push_back(QObject::connect(screen, &QScreen::physicalDotsPerInchChanged,
                q, [this] { invalidate("screen scale changed"); }));
        }
        invalidate("screen list changed");
    }

#ifdef OPENNOW_WAYLAND_HDR
    wl_registry *registry = nullptr;
    wl_callback *sync = nullptr;
    wp_color_manager_v1 *manager = nullptr;
    wp_color_management_output_v1 *output = nullptr;
    wl_output *nativeOutput = nullptr;
    QPointer<QScreen> outputScreen;
    uint32_t managerName = 0;
    bool registryReady = false;
    bool managerReady = false;
    bool supportsWindowsScRgb = false;
    bool supportsParametric = false;
    bool supportsPq = false;
    bool supportsBt2020 = false;
    wp_image_description_v1 *description = nullptr;
    wp_image_description_info_v1 *information = nullptr;
    wp_color_management_surface_v1 *colorManagedSurface = nullptr;
    wl_surface *nativeSurface = nullptr;
    wp_image_description_v1 *surfaceDescription = nullptr;
    int surfaceDescriptionColorSpace = -1;
    QTimer requestTimeout;
    quint64 requestGeneration = 0;
    Description metadata;

    static wl_display *display()
    {
        auto *native = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        return native ? native->display() : nullptr;
    }

    static wl_output *screenOutput(QScreen *screen)
    {
        auto *native = QGuiApplication::platformNativeInterface();
        return native && screen
            ? static_cast<wl_output *>(native->nativeResourceForScreen("output", screen)) : nullptr;
    }

    void clearOutput()
    {
        if (output) wp_color_management_output_v1_destroy(output);
        output = nullptr;
        nativeOutput = nullptr;
        outputScreen = nullptr;
    }

    void clearRequest()
    {
        requestTimeout.stop();
        if (information) wp_image_description_info_v1_destroy(information);
        if (description) wp_image_description_v1_destroy(description);
        information = nullptr;
        description = nullptr;
    }

    void clearSurfaceDescription()
    {
        if (surfaceDescription) wp_image_description_v1_destroy(surfaceDescription);
        surfaceDescription = nullptr;
        surfaceDescriptionColorSpace = -1;
    }

    void resetSurfaceColorManagement()
    {
        clearSurfaceDescription();
        if (colorManagedSurface)
            wp_color_management_surface_v1_destroy(colorManagedSurface);
        colorManagedSurface = nullptr;
        nativeSurface = nullptr;
        appliedSurfaceColorSpace.store(tagSurface ? int(SurfaceColorSpace::Sdr)
                                                  : requestedSurfaceColorSpace.load());
        failedSurfaceColorSpace.store(-1);
    }

    static wl_surface *windowSurface(QWindow *window)
    {
        auto *native = QGuiApplication::platformNativeInterface();
        return native && window
            ? static_cast<wl_surface *>(native->nativeResourceForWindow("surface", window)) : nullptr;
    }

    void finishSurfaceDescription(bool ready)
    {
        if (!surfaceDescription) return;
        const auto colorSpace = surfaceDescriptionColorSpace;
        if (ready && colorSpace == requestedSurfaceColorSpace.load()
                && colorManagedSurface && nativeSurface) {
            wp_color_management_surface_v1_set_image_description(colorManagedSurface,
                surfaceDescription, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
            wl_display_flush(display());
            appliedSurfaceColorSpace.store(colorSpace);
            failedSurfaceColorSpace.store(-1);
        } else if (colorSpace == requestedSurfaceColorSpace.load()) {
            failedSurfaceColorSpace.store(colorSpace);
            qWarning("Wayland HDR: compositor rejected the requested surface color description.");
        }
        clearSurfaceDescription();
        emit q->changed();
        if (requestedSurfaceColorSpace.load() != colorSpace) applySurfaceColorSpace();
    }

    static void surfaceDescriptionReady(void *data, wp_image_description_v1 *, uint32_t)
    {
        static_cast<Private *>(data)->finishSurfaceDescription(true);
    }

    static void surfaceDescriptionFailed(void *data, wp_image_description_v1 *, uint32_t,
                                         const char *message)
    {
        auto *d = static_cast<Private *>(data);
        if (message) qWarning("Wayland HDR: surface color description failed: %s", message);
        d->finishSurfaceDescription(false);
    }

    void applySurfaceColorSpace()
    {
        if (!tagSurface) return;
        if (!surfaceAlive || !window || !manager || !managerReady) return;
        auto *surface = windowSurface(window);
        if (!surface) return;
        if (nativeSurface != surface) {
            resetSurfaceColorManagement();
            nativeSurface = surface;
        }

        const int requested = requestedSurfaceColorSpace.load();
        const int applied = appliedSurfaceColorSpace.load();
        if (requested == int(SurfaceColorSpace::Sdr)) {
            if (surfaceDescription) clearSurfaceDescription();
            if (colorManagedSurface && applied != requested) {
                wp_color_management_surface_v1_unset_image_description(colorManagedSurface);
                wl_display_flush(display());
            }
            failedSurfaceColorSpace.store(-1);
            if (applied != requested) {
                appliedSurfaceColorSpace.store(requested);
                emit q->changed();
            }
            return;
        }

        if ((requested == int(SurfaceColorSpace::ScRgb) && !supportsWindowsScRgb)
                || (requested == int(SurfaceColorSpace::Hdr10)
                    && !(supportsParametric && supportsPq && supportsBt2020))) {
            failedSurfaceColorSpace.store(requested);
            emit q->changed();
            return;
        }
        if (applied == requested && !surfaceDescription) return;
        if (surfaceDescription) {
            if (surfaceDescriptionColorSpace == requested) return;
            clearSurfaceDescription();
        }
        if (!colorManagedSurface)
            colorManagedSurface = wp_color_manager_v1_get_surface(manager, surface);
        if (!colorManagedSurface) {
            failedSurfaceColorSpace.store(requested);
            emit q->changed();
            return;
        }

        if (requested == int(SurfaceColorSpace::ScRgb)) {
            surfaceDescription = wp_color_manager_v1_create_windows_scrgb(manager);
        } else {
            auto *creator = wp_color_manager_v1_create_parametric_creator(manager);
            if (creator) {
                wp_image_description_creator_params_v1_set_tf_named(
                    creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
                wp_image_description_creator_params_v1_set_primaries_named(
                    creator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
                surfaceDescription = wp_image_description_creator_params_v1_create(creator);
            }
        }
        if (!surfaceDescription) {
            failedSurfaceColorSpace.store(requested);
            emit q->changed();
            return;
        }
        surfaceDescriptionColorSpace = requested;
        static const wp_image_description_v1_listener listener{
            surfaceDescriptionFailed,
            surfaceDescriptionReady
        };
        wp_image_description_v1_add_listener(surfaceDescription, &listener, this);
        wl_display_flush(display());
    }

    void finishRequest(bool complete)
    {
        const bool current = requestGeneration == generation;
        metadata.complete = complete;
        const bool validOutput = current && output && eligibleScreen() == outputScreen
            && screenOutput(outputScreen) == nativeOutput;
        State result = validOutput ? stateForDescription(metadata) : State{};
        result.ready = current;
        if (result.supported) {
            result.supportsScRgb = supportsWindowsScRgb;
            result.supportsHdr10 = supportsParametric && supportsPq && supportsBt2020;
            result.supported = result.supportsScRgb || result.supportsHdr10;
        }
        if (current) {
            const QString screenName = outputScreen ? outputScreen->name() : QString();
            if (!validOutput)
                logDecision("unsupported: target output changed before the image description completed");
            else if (!result.supported)
                logDecision(QByteArray("unsupported: output ") + screenName.toUtf8()
                    + " image description rejected (need complete ICC-free color metadata and HDR target headroom; "
                      "ready=" + QByteArray::number(metadata.ready) + " complete="
                    + QByteArray::number(metadata.complete) + " transfer="
                    + QByteArray::number(metadata.transferFunction)
                    + " white=" + QByteArray::number(metadata.white) + " max="
                    + QByteArray::number(metadata.maximum) + " target="
                    + QByteArray::number(metadata.targetMaximum) + ")");
            else
                logDecision(QByteArray("supported: output ") + screenName.toUtf8() + " white="
                    + QByteArray::number(result.whiteNits) + " max=" + QByteArray::number(result.maximumNits));
        }
        clearRequest();
        if (current) q->publish(result);
        else schedule();
    }

    static std::array<double, 8> chromaticities(int32_t r_x, int32_t r_y, int32_t g_x,
        int32_t g_y, int32_t b_x, int32_t b_y, int32_t w_x, int32_t w_y)
    {
        constexpr double scale = 1'000'000.0;
        return {double(r_x) / scale, double(r_y) / scale, double(g_x) / scale,
            double(g_y) / scale, double(b_x) / scale, double(b_y) / scale,
            double(w_x) / scale, double(w_y) / scale};
    }

    static void informationDone(void *data, wp_image_description_info_v1 *)
    {
        static_cast<Private *>(data)->finishRequest(true);
    }

    static void descriptionFailed(void *data, wp_image_description_v1 *, uint32_t, const char *)
    {
        static_cast<Private *>(data)->finishRequest(false);
    }

    static void descriptionReady(void *data, wp_image_description_v1 *, uint32_t)
    {
        auto *d = static_cast<Private *>(data);
        if (d->requestGeneration != d->generation) {
            d->finishRequest(false);
            return;
        }
        d->metadata.ready = true;
        static const wp_image_description_info_v1_listener listener{
            informationDone,
            [](void *data, wp_image_description_info_v1 *, int32_t fd, uint32_t) {
                close(fd);
                static_cast<Private *>(data)->metadata.icc = true;
            },
            [](void *data, wp_image_description_info_v1 *, int32_t r_x, int32_t r_y,
               int32_t g_x, int32_t g_y, int32_t b_x, int32_t b_y, int32_t w_x, int32_t w_y) {
                auto *d = static_cast<Private *>(data);
                d->metadata.primaries = true;
                d->metadata.primariesValue =
                    chromaticities(r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y);
            },
            [](void *, wp_image_description_info_v1 *, uint32_t) {},
            [](void *data, wp_image_description_info_v1 *, uint32_t) {
                static_cast<Private *>(data)->metadata.transferFunction = true;
            },
            [](void *data, wp_image_description_info_v1 *, uint32_t) {
                static_cast<Private *>(data)->metadata.transferFunction = true;
            },
            [](void *data, wp_image_description_info_v1 *, uint32_t min, uint32_t max, uint32_t ref) {
                auto *d = static_cast<Private *>(data);
                d->metadata.luminances = true;
                d->metadata.minimum = double(min) / 10000.0;
                d->metadata.maximum = max;
                d->metadata.white = ref;
            },
            [](void *data, wp_image_description_info_v1 *, int32_t r_x, int32_t r_y,
               int32_t g_x, int32_t g_y, int32_t b_x, int32_t b_y, int32_t w_x, int32_t w_y) {
                auto *d = static_cast<Private *>(data);
                d->metadata.targetPrimaries = true;
                d->metadata.targetPrimariesValue =
                    chromaticities(r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y);
            },
            [](void *data, wp_image_description_info_v1 *, uint32_t min, uint32_t max) {
                auto *d = static_cast<Private *>(data);
                d->metadata.targetLuminance = true;
                d->metadata.targetMinimum = double(min) / 10000.0;
                d->metadata.targetMaximum = max;
            },
            [](void *, wp_image_description_info_v1 *, uint32_t) {},
            [](void *, wp_image_description_info_v1 *, uint32_t) {}
        };
        d->information = wp_image_description_v1_get_information(d->description);
        wp_image_description_info_v1_add_listener(d->information, &listener, d);
        wl_display_flush(display());
    }

    static void global(void *data, wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t)
    {
        auto *d = static_cast<Private *>(data);
        if (QByteArrayView(interface) != wp_color_manager_v1_interface.name || d->manager) return;
        static const wp_color_manager_v1_listener listener{
            [](void *, wp_color_manager_v1 *, uint32_t) {},
            [](void *data, wp_color_manager_v1 *, uint32_t feature) {
                auto *d = static_cast<Private *>(data);
                if (feature == WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB)
                    d->supportsWindowsScRgb = true;
                if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC)
                    d->supportsParametric = true;
            },
            [](void *data, wp_color_manager_v1 *, uint32_t tf) {
                if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ)
                    static_cast<Private *>(data)->supportsPq = true;
            },
            [](void *data, wp_color_manager_v1 *, uint32_t primaries) {
                if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020)
                    static_cast<Private *>(data)->supportsBt2020 = true;
            },
            [](void *data, wp_color_manager_v1 *) {
                auto *d = static_cast<Private *>(data);
                d->managerReady = true;
                d->invalidate("Wayland color-management manager ready");
                d->applySurfaceColorSpace();
            }
        };
        d->managerName = name;
        d->manager = static_cast<wp_color_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1));
        wp_color_manager_v1_add_listener(d->manager, &listener, d);
        d->invalidate("Wayland color-management manager discovered");
    }

    static void globalRemoved(void *data, wl_registry *, uint32_t name)
    {
        auto *d = static_cast<Private *>(data);
        d->invalidate("Wayland global removed");
        d->clearOutput();
        if (name == d->managerName && d->manager) {
            d->resetSurfaceColorManagement();
            wp_color_manager_v1_destroy(d->manager);
            d->manager = nullptr;
            d->managerName = 0;
            d->managerReady = false;
            d->supportsWindowsScRgb = false;
            d->supportsParametric = false;
            d->supportsPq = false;
            d->supportsBt2020 = false;
        }
    }
#endif

    void refresh()
    {
#ifdef OPENNOW_WAYLAND_HDR
        if (!QGuiApplication::platformName().startsWith(QStringLiteral("wayland"))) {
            State result;
            result.ready = true;
            q->publish(result);
            return;
        }
        applySurfaceColorSpace();
        if (!registryReady || (managerName != 0 && !managerReady)) {
            logDecision("checking: waiting for Wayland color-management discovery");
            q->publish({});
            return;
        }
        if (!managerReady || !manager) {
            logDecision("unsupported: compositor does not expose wp_color_manager_v1");
            clearOutput();
            State result;
            result.ready = true;
            q->publish(result);
            return;
        }
        auto *screen = eligibleScreen();
        auto *native = screenOutput(screen);
        if (!native) {
            logDecision(screen
                ? QByteArray("unsupported: no wl_output for screen ") + screen->name().toUtf8()
                : QByteArray("unsupported: window is hidden, not yet exposed, or larger than its screen (")
                    + QByteArray::number(QGuiApplication::screens().size()) + " screens connected)");
            clearOutput();
            if (screen) {
                State result;
                result.ready = true;
                q->publish(result);
            } else if (window && surfaceAlive && window->isVisible()) {
                State result;
                result.ready = true;
                q->publish(result);
            } else {
                q->publish({});
            }
            return;
        }
        if (outputScreen != screen || nativeOutput != native) {
            clearOutput();
            outputScreen = screen;
            nativeOutput = native;
            static const wp_color_management_output_v1_listener listener{
                [](void *data, wp_color_management_output_v1 *) {
                    static_cast<Private *>(data)->invalidate("Wayland output description changed");
                }
            };
            output = wp_color_manager_v1_get_output(manager, native);
            wp_color_management_output_v1_add_listener(output, &listener, this);
        }
        if (description) return;
        requestGeneration = generation;
        metadata = {};
        static const wp_image_description_v1_listener listener{descriptionFailed, descriptionReady};
        description = wp_color_management_output_v1_get_image_description(output);
        wp_image_description_v1_add_listener(description, &listener, this);
        requestTimeout.start();
        wl_display_flush(display());
#else
        State result;
        result.ready = true;
        q->publish(result);
#endif
    }
};

WaylandHdrOutput::WaylandHdrOutput(QObject *parent)
    : QObject(parent), d(std::make_unique<Private>())
{
    Q_ASSERT(QThread::currentThread() == qGuiApp->thread());
    d->q = this;
    connect(qGuiApp, &QGuiApplication::screenAdded, this, [this] { d->watchScreens(); });
    connect(qGuiApp, &QGuiApplication::screenRemoved, this, [this] { d->watchScreens(); });
    d->watchScreens();
#ifdef OPENNOW_WAYLAND_HDR
    if (!QGuiApplication::platformName().startsWith(QStringLiteral("wayland"))) return;
    d->requestTimeout.setSingleShot(true);
    d->requestTimeout.setInterval(2500);
    connect(&d->requestTimeout, &QTimer::timeout, this, [this] {
        d->finishRequest(false);
        d->schedule();
    });
    auto *display = Private::display();
    if (!display) {
        d->registryReady = true;
        d->schedule();
        return;
    }
    static const wl_registry_listener registryListener{Private::global, Private::globalRemoved};
    static const wl_callback_listener syncListener{
        [](void *data, wl_callback *callback, uint32_t) {
            auto *d = static_cast<Private *>(data);
            wl_callback_destroy(callback);
            d->sync = nullptr;
            d->registryReady = true;
            d->schedule();
        }
    };
    d->registry = wl_display_get_registry(display);
    wl_registry_add_listener(d->registry, &registryListener, d.get());
    d->sync = wl_display_sync(display);
    wl_callback_add_listener(d->sync, &syncListener, d.get());
    wl_display_flush(display);
#endif
}

WaylandHdrOutput::~WaylandHdrOutput()
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (d->window) d->window->removeEventFilter(this);
#ifdef OPENNOW_WAYLAND_HDR
    d->resetSurfaceColorManagement();
    d->clearRequest();
    d->clearOutput();
    if (d->sync) wl_callback_destroy(d->sync);
    if (d->manager) wp_color_manager_v1_destroy(d->manager);
    if (d->registry) wl_registry_destroy(d->registry);
#endif
}

void WaylandHdrOutput::attach(QWindow *window)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (d->window == window) return;
    if (d->window) d->window->removeEventFilter(this);
    for (const auto &connection : d->windowConnections) disconnect(connection);
    d->windowConnections.clear();
#ifdef OPENNOW_WAYLAND_HDR
    d->resetSurfaceColorManagement();
#endif
    d->window = window;
    d->surfaceAlive = window && window->handle();
    if (window) {
        window->installEventFilter(this);
        d->windowConnections.push_back(connect(window, &QWindow::screenChanged,
            this, [this] { d->invalidate("window screen changed"); }));
        d->windowConnections.push_back(connect(window, &QWindow::visibleChanged,
            this, [this] { d->windowGeometryChanged(); }));
        d->windowConnections.push_back(connect(window, &QObject::destroyed, this, [this] {
            d->surfaceAlive = false;
            d->invalidate("window destroyed");
        }));
    }
    d->invalidate("window attached");
}

void WaylandHdrOutput::requestSurfaceColorSpace(SurfaceColorSpace colorSpace)
{
    const int requested = int(colorSpace);
    if (d->requestedSurfaceColorSpace.exchange(requested) == requested) return;
#ifdef OPENNOW_WAYLAND_HDR
    if (!d->tagSurface) {
        // The presenting Vulkan swapchain owns the surface image description.
        d->appliedSurfaceColorSpace.store(requested);
        d->failedSurfaceColorSpace.store(-1);
        return;
    }
    QMetaObject::invokeMethod(this, [this] { d->applySurfaceColorSpace(); }, Qt::QueuedConnection);
#else
    if (colorSpace == SurfaceColorSpace::Sdr)
        d->appliedSurfaceColorSpace.store(requested);
    else
        d->failedSurfaceColorSpace.store(requested);
    emit changed();
#endif
}

bool WaylandHdrOutput::surfaceColorSpaceReady(SurfaceColorSpace colorSpace) const
{
    return d->appliedSurfaceColorSpace.load() == int(colorSpace);
}

bool WaylandHdrOutput::surfaceColorSpaceFailed(SurfaceColorSpace colorSpace) const
{
    return d->failedSurfaceColorSpace.load() == int(colorSpace);
}

WaylandHdrOutput::State WaylandHdrOutput::state() const
{
    QMutexLocker lock(&d->mutex);
    return d->snapshot;
}

bool WaylandHdrOutput::frameFitsScreen(const QRect &frame, const QRect &screen)
{
    return !frame.isEmpty() && !screen.isEmpty() && frame.width() <= screen.width()
        && frame.height() <= screen.height();
}

void WaylandHdrOutput::publish(State value)
{
    {
        QMutexLocker lock(&d->mutex);
        const auto &snapshot = d->snapshot;
        if (snapshot.ready == value.ready && snapshot.supported == value.supported
            && snapshot.whiteNits == value.whiteNits
            && snapshot.supportsScRgb == value.supportsScRgb
            && snapshot.supportsHdr10 == value.supportsHdr10
            && snapshot.targetLuminanceProvided == value.targetLuminanceProvided
            && snapshot.minimumNits == value.minimumNits && snapshot.maximumNits == value.maximumNits
            && snapshot.targetMinimumNits == value.targetMinimumNits
            && snapshot.targetMaximumNits == value.targetMaximumNits
            && snapshot.targetPrimaries == value.targetPrimaries)
            return;
        d->snapshot = value;
    }
    emit changed();
}

WaylandHdrOutput::State WaylandHdrOutput::stateForDescription(const Description &value)
{
    State state;
    state.ready = true;
    // Any named or power transfer function qualifies (KWin reports gamma 2.2 in HDR mode);
    // HDR is decided by luminance headroom above the reference white below.
    if (!value.ready || !value.complete || !value.primaries || !value.transferFunction || value.icc
        || !value.luminances || !std::isfinite(value.white)
        || value.white <= 0.0 || !std::isfinite(value.minimum)
        || value.minimum < 0.0 || value.minimum >= value.white || !std::isfinite(value.maximum)
        // The encoding itself needs headroom: KWin in SDR mode reports gamma 2.2 with its
        // maximum equal to the reference white while still advertising the display target.
        || value.maximum <= value.white || value.maximum > 10000.0)
        return state;
    if (value.targetLuminance) {
        if (!std::isfinite(value.targetMinimum) || value.targetMinimum < 0.0
            || value.targetMinimum >= value.white || !std::isfinite(value.targetMaximum)
            || value.targetMaximum <= value.white || value.targetMaximum > 10000.0)
            return state;
    }
    const auto &primaries = value.targetPrimaries ? value.targetPrimariesValue : value.primariesValue;
    for (double coordinate : primaries)
        if (!std::isfinite(coordinate) || coordinate < 0.0 || coordinate > 1.0) return state;
    if (value.targetLuminance) {
        state.targetLuminanceProvided = true;
        state.targetMinimumNits = float(value.targetMinimum);
        state.targetMaximumNits = float(value.targetMaximum);
    }
    state.supported = true;
    state.whiteNits = float(value.white);
    state.minimumNits = float(value.minimum);
    state.maximumNits = float(value.maximum);
    state.targetPrimaries = primaries;
    return state;
}

bool WaylandHdrOutput::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == d->window) {
        switch (event->type()) {
        case QEvent::PlatformSurface:
            if (static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType()
                    == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) {
#ifdef OPENNOW_WAYLAND_HDR
                d->resetSurfaceColorManagement();
#endif
                d->surfaceAlive = false;
            } else {
                d->surfaceAlive = true;
            }
            d->invalidate("window platform surface changed");
            break;
        case QEvent::Move:
        case QEvent::Resize:
            d->windowGeometryChanged();
            break;
        case QEvent::Show:
        case QEvent::Hide:
        case QEvent::WindowStateChange:
            d->windowGeometryChanged();
            break;
        case QEvent::DevicePixelRatioChange:
            break;
        default:
            break;
        }
    }
    return QObject::eventFilter(watched, event);
}
