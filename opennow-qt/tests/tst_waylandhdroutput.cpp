#include "streaming/rendering/WaylandHdrOutput.h"

#include <QGuiApplication>
#include <QScreen>
#include <QSignalSpy>
#include <QTest>
#include <QWindow>
#include <limits>

class WaylandHdrOutputTest : public QObject
{
    Q_OBJECT
    using Description = WaylandHdrOutput::Description;

    static Description hdrDescription()
    {
        Description value;
        value.ready = value.complete = value.primaries = value.transferFunction = true;
        value.luminances = value.targetLuminance = true;
        value.minimum = value.targetMinimum = 0.005;
        value.maximum = 10000;
        value.white = 203;
        value.targetMaximum = 1000;
        value.primariesValue = {0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.3127, 0.329};
        return value;
    }

private slots:
    void configuredPqWithHeadroom()
    {
        auto value = hdrDescription();
        // Compositors scale the reference white with the display brightness, so a dimmed
        // HDR output legitimately reports a white well below 80 nits.
        for (double white : {58.0, 80.0, 203.0, 500.0, 501.0, 600.0, 999.0}) {
            value.white = white;
            const auto state = WaylandHdrOutput::stateForDescription(value);
            QVERIFY(state.supported);
            QCOMPARE(state.whiteNits, float(white));
        }
    }

    void incompleteDescriptionsFailClosed()
    {
        const auto emptyState = WaylandHdrOutput::stateForDescription({});
        QVERIFY(emptyState.ready);
        QVERIFY(!emptyState.supported);
        for (bool Description::*field : {&Description::ready, &Description::complete,
                 &Description::primaries, &Description::transferFunction,
                 &Description::luminances}) {
            auto value = hdrDescription();
            value.*field = false;
            const auto state = WaylandHdrOutput::stateForDescription(value);
            QVERIFY(state.ready);
            QVERIFY(!state.supported);
            QCOMPARE(state.whiteNits, 203.0f);
        }
    }

    void omittedTargetLuminanceUsesEncodingHeadroomWithoutPublishingTarget()
    {
        auto value = hdrDescription();
        value.targetLuminance = false;
        const double nan = std::numeric_limits<double>::quiet_NaN();
        value.targetMinimum = value.targetMaximum = nan;
        const auto state = WaylandHdrOutput::stateForDescription(value);
        QVERIFY(state.supported);
        QVERIFY(!state.targetLuminanceProvided);
        QCOMPARE(state.whiteNits, 203.0f);
        QCOMPARE(state.minimumNits, 0.005f);
        QCOMPARE(state.maximumNits, 10000.0f);
        QCOMPARE(state.targetMinimumNits, 0.0f);
        QCOMPARE(state.targetMaximumNits, 0.0f);

        for (double peak : {80.0, 203.0, 10001.0, nan}) {
            value.maximum = peak;
            QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
        }
    }

    void kwinGammaDescriptionWithHeadroom()
    {
        // KWin reports gamma 2.2 in HDR mode; the transfer function itself is not evidence.
        auto value = hdrDescription();
        value.minimum = value.targetMinimum = 0;
        value.maximum = value.targetMaximum = 700;
        value.white = 600;
        const auto state = WaylandHdrOutput::stateForDescription(value);
        QVERIFY(state.supported);
        QVERIFY(state.targetLuminanceProvided);
        QCOMPARE(state.whiteNits, 600.0f);
        QCOMPARE(state.targetMaximumNits, 700.0f);

        auto sdrWithTarget = value;
        sdrWithTarget.maximum = value.white;
        QVERIFY(!WaylandHdrOutput::stateForDescription(sdrWithTarget).supported);
        sdrWithTarget.maximum = sdrWithTarget.targetMaximum = 600;
        QVERIFY(!WaylandHdrOutput::stateForDescription(sdrWithTarget).supported);
        sdrWithTarget.maximum = 700;
        QVERIFY(!WaylandHdrOutput::stateForDescription(sdrWithTarget).supported);

        auto sdrWithoutTarget = value;
        sdrWithoutTarget.targetLuminance = false;
        sdrWithoutTarget.maximum = 600;
        QVERIFY(!WaylandHdrOutput::stateForDescription(sdrWithoutTarget).supported);
    }

    void transferFunctionDoesNotDetermineHdrHeadroom()
    {
        auto value = hdrDescription();
        QVERIFY(WaylandHdrOutput::stateForDescription(value).supported);
        value.targetMaximum = value.white;
        QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
        value = hdrDescription();
        value.transferFunction = false;
        QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
        value = hdrDescription();
        value.icc = true;
        QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
    }

    void headroomUsesTargetNotEncodingMaximum()
    {
        auto value = hdrDescription();
        for (double peak : {80.0, 203.0}) {
            value.targetMaximum = peak;
            QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
        }
    }

    void invalidLuminancesFailClosed()
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const double infinity = std::numeric_limits<double>::infinity();
        for (double Description::*field : {&Description::white, &Description::minimum,
                 &Description::maximum, &Description::targetMinimum, &Description::targetMaximum}) {
            for (double invalid : {nan, infinity, -1.0}) {
                auto value = hdrDescription();
                value.*field = invalid;
                QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
            }
        }
        for (double white : {0.0, 1000.0, 1001.0}) {
            auto value = hdrDescription();
            value.white = white;
            QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
        }
        auto atPqLimit = hdrDescription();
        atPqLimit.white = atPqLimit.maximum = atPqLimit.targetMaximum = 10000.0;
        QVERIFY(!WaylandHdrOutput::stateForDescription(atPqLimit).supported);
        auto value = hdrDescription();
        value.targetMaximum = 10001;
        QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
    }

    void publishedLuminancesAndTargetPrimariesCarryMeasuredValues()
    {
        auto value = hdrDescription();
        value.minimum = 0.005;
        value.maximum = 10000;
        value.white = 203;
        value.targetMinimum = 0.0005;
        value.targetMaximum = 620;
        const auto state = WaylandHdrOutput::stateForDescription(value);
        QVERIFY(state.supported);
        QVERIFY(state.targetLuminanceProvided);
        QCOMPARE(state.whiteNits, 203.0f);
        QCOMPARE(state.minimumNits, 0.005f);
        QCOMPARE(state.maximumNits, 10000.0f);
        QCOMPARE(state.targetMinimumNits, 0.0005f);
        QCOMPARE(state.targetMaximumNits, 620.0f);
        QCOMPARE(state.targetPrimaries[0], 0.68);
        QCOMPARE(state.targetPrimaries[7], 0.329);
    }

    void targetPrimariesOverrideTheEncodingVolume()
    {
        auto value = hdrDescription();
        value.targetPrimaries = true;
        value.targetPrimariesValue = {0.708, 0.292, 0.17, 0.797, 0.131, 0.046, 0.3127, 0.329};
        const auto state = WaylandHdrOutput::stateForDescription(value);
        QVERIFY(state.supported);
        QCOMPARE(state.targetPrimaries[0], 0.708);
        auto withoutTarget = hdrDescription();
        const auto encodingVolume = WaylandHdrOutput::stateForDescription(withoutTarget);
        QVERIFY(encodingVolume.supported);
        QCOMPARE(encodingVolume.targetPrimaries[0], 0.68);
    }

    void invalidPrimariesFailClosed()
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const double infinity = std::numeric_limits<double>::infinity();
        for (size_t index = 0; index < 8; ++index) {
            for (double invalid : {nan, infinity, -0.1, 1.5}) {
                auto value = hdrDescription();
                value.targetPrimaries = true;
                value.targetPrimariesValue[index] = invalid;
                QVERIFY(!WaylandHdrOutput::stateForDescription(value).supported);
                auto encoding = hdrDescription();
                encoding.primariesValue[index] = invalid;
                QVERIFY(!WaylandHdrOutput::stateForDescription(encoding).supported);
            }
        }
    }

    void unsupportedDescriptionsPublishNoMeasuredValues()
    {
        const auto state = WaylandHdrOutput::stateForDescription({});
        QVERIFY(!state.supported);
        QCOMPARE(state.minimumNits, 0.0f);
        QCOMPARE(state.maximumNits, 0.0f);
        QCOMPARE(state.targetMinimumNits, 0.0f);
        QCOMPARE(state.targetMaximumNits, 0.0f);
        for (double coordinate : state.targetPrimaries) QCOMPARE(coordinate, 0.0);
    }

    void windowFitsScreenIgnoresStaleWaylandPosition()
    {
        const QRect secondScreen(3840, 0, 3840, 2160);
        QVERIFY(WaylandHdrOutput::frameFitsScreen(QRect(0, 0, 1280, 720), secondScreen));
        QVERIFY(WaylandHdrOutput::frameFitsScreen(QRect(100, 100, 3840, 2160), secondScreen));
        QVERIFY(!WaylandHdrOutput::frameFitsScreen(QRect(0, 0, 3841, 2160), secondScreen));
        QVERIFY(!WaylandHdrOutput::frameFitsScreen(QRect(0, 0, 3840, 2161), secondScreen));
        QVERIFY(!WaylandHdrOutput::frameFitsScreen(QRect(), secondScreen));
        QVERIFY(!WaylandHdrOutput::frameFitsScreen(QRect(0, 0, 100, 100), QRect()));
    }

    void containedGeometryChangesKeepHdrUntilWindowExceedsScreen()
    {
        QWindow window;
        const QRect screenGeometry = window.screen()->geometry();
        const QPoint inside = screenGeometry.topLeft() + QPoint(48, 48);
        window.setGeometry(QRect(inside, QSize(128, 128)));
        window.show();
        WaylandHdrOutput observer;
        observer.attach(&window);
        QCoreApplication::processEvents();
        QVERIFY(WaylandHdrOutput::frameFitsScreen(window.frameGeometry(), screenGeometry));

        observer.publish(WaylandHdrOutput::stateForDescription(hdrDescription()));
        QSignalSpy changes(&observer, &WaylandHdrOutput::changed);
        window.setPosition(inside + QPoint(24, 24));
        window.resize(160, 160);
        QCoreApplication::processEvents();
        QVERIFY(observer.state().supported);
        QCOMPARE(changes.count(), 0);

        window.resize(screenGeometry.width() + 1, 160);
        QTRY_VERIFY(!observer.state().supported);
        QTRY_VERIFY(observer.state().ready);
        QVERIFY(changes.count() > 0);

        window.resize(160, 160);
        window.setPosition(inside);
        QTRY_VERIFY(observer.state().ready);
        QVERIFY(!observer.state().supported);
    }

    void nonWaylandAndWindowLifecycleFailClosed()
    {
        QVERIFY(!QGuiApplication::platformName().startsWith(QStringLiteral("wayland")));
        WaylandHdrOutput observer;
        QVERIFY(!observer.state().ready);
        QVERIFY(!observer.state().supported);
        {
            QWindow window;
            observer.attach(&window);
            window.show();
            QCoreApplication::processEvents();
            QTRY_VERIFY(observer.state().ready);
            QVERIFY(!observer.state().supported);
            window.resize(100, 100);
            window.destroy();
            QCoreApplication::processEvents();
            QTRY_VERIFY(observer.state().ready);
            QVERIFY(!observer.state().supported);
            window.create();
            QCoreApplication::processEvents();
            QTRY_VERIFY(observer.state().ready);
            QVERIFY(!observer.state().supported);
        }
        QCoreApplication::processEvents();
        observer.attach(nullptr);
        QVERIFY(!observer.state().supported);
        QCOMPARE(observer.state().whiteNits, 203.0f);
    }
};

QTEST_MAIN(WaylandHdrOutputTest)
#include "tst_waylandhdroutput.moc"
