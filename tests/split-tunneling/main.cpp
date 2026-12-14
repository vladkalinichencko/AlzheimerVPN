#include <QtTest>
#include "core/controllers/ipSplitTunnelingController.h"
#include "core/utils/splitTunnelRoutePlanner.h"
#include "ui/models/ipSplitTunnelingModel.h"

using State = IpSplitTunnelingController::CheckState;

class SplitTunnelingTests : public QObject
{
    Q_OBJECT

    static void deliver(IpSplitTunnelingController &controller, const QString &host, QHostInfo info)
    {
        const int id = controller.siteCheck(host).lookupId;
        QHostInfo::abortHostLookup(id);
        info.setLookupId(id);
        QVERIFY(QMetaObject::invokeMethod(&controller, "onHostResolved", Qt::DirectConnection,
                                         Q_ARG(QString, host), Q_ARG(QHostInfo, info)));
    }

    static void deliverCache(IpSplitTunnelingController &controller, RouteMode mode, const QString &host, QHostInfo info)
    {
        const QString key = controller.cacheLookupKey(mode, host);
        auto it = controller.m_cacheLookups.find(key);
        QVERIFY(it != controller.m_cacheLookups.end());
        const int id = it->lookupId;
        QVERIFY(id >= 0);
        QHostInfo::abortHostLookup(id);
        info.setLookupId(id);
        controller.handleCacheLookupResult(mode, host, info);
    }

private slots:
    void liveResolverReachesSuccessAndFailure()
    {
        if (!qEnvironmentVariableIsSet("SPLIT_TEST_LIVE_DNS")) {
            QSKIP("Set SPLIT_TEST_LIVE_DNS=1 to exercise the system resolver");
        }
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        QVERIFY(controller.addSite("example.com"));
        QVERIFY(controller.addSite("split-check.invalid"));
        QTRY_VERIFY_WITH_TIMEOUT(controller.siteCheck("example.com").state != State::Resolving, 15000);
        QTRY_VERIFY_WITH_TIMEOUT(controller.siteCheck("split-check.invalid").state != State::Resolving, 15000);
        QCOMPARE(controller.siteCheck("example.com").state, State::Resolved);
        QCOMPARE(controller.siteCheck("split-check.invalid").state, State::Failed);
        QVERIFY(!controller.siteCheck("split-check.invalid").error.isEmpty());
    }

    void lookupFailureAndRetryReachTheRow()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        IpSplitTunnelingModel model;
        model.setController(&controller);
        connect(&repository, &SecureAppSettingsRepository::sitesChanged, &model, [&] {
            model.updateModel(controller.getCurrentSites());
        });
        QVERIFY(controller.addSite("missing.invalid"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(controller.siteCheck("missing.invalid").state, State::Resolving);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QHostInfo failure;
        failure.setError(QHostInfo::HostNotFound);
        failure.setErrorString("Host not found");
        deliver(controller, "missing.invalid", failure);
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QCOMPARE(controller.siteCheck("missing.invalid").error, "Host not found");
        QVERIFY(!changed.isEmpty());
        controller.checkSite("missing.invalid");
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckSucceededRole).toBool());
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QHostInfo success;
        success.setAddresses({QHostAddress("192.0.2.1"), QHostAddress("192.0.2.2"), QHostAddress("2001:db8::1")});
        deliver(controller, "missing.invalid", success);
        QCOMPARE(controller.siteCheck("missing.invalid").state, State::Resolved);
        QCOMPARE(controller.getCurrentSites().first().second, QStringList({"192.0.2.1", "192.0.2.2"}));
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckSucceededRole).toBool());
        const auto exported = QJsonDocument::fromJson(controller.exportSitesToJson()).array().first().toObject();
        QCOMPARE(exported.value("ips").toArray().size(), 2);
        QCOMPARE(exported.keys(), QStringList({"hostname", "ip", "ips"}));
    }

    void failedRefreshKeepsSavedAddresses()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        controller.addSites({{"saved.invalid", {"192.0.2.10"}}}, false);
        IpSplitTunnelingModel model;
        model.setController(&controller);
        model.updateModel(controller.getCurrentSites());
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckSucceededRole).toBool());
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QCOMPARE(controller.siteCheck("saved.invalid").state, State::Unchecked);
        controller.checkSite("saved.invalid");
        QHostInfo noIpv4;
        noIpv4.setAddresses({QHostAddress("2001:db8::1")});
        deliver(controller, "saved.invalid", noIpv4);
        QCOMPARE(controller.siteCheck("saved.invalid").state, State::Failed);
        QVERIFY(!controller.siteCheck("saved.invalid").error.isEmpty());
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckSucceededRole).toBool());
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QCOMPARE(SecureAppSettingsRepository::siteIpList(repository.vpnSites(controller.getRouteMode()).value("saved.invalid")),
                 QStringList({"192.0.2.10"}));
    }

    void removedAndReplacedRulesIgnoreLateAnswers()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        QVERIFY(controller.addSite("late.invalid"));
        QHostInfo stale;
        stale.setLookupId(controller.siteCheck("late.invalid").lookupId);
        stale.setAddresses({QHostAddress("192.0.2.99")});
        QVERIFY(controller.removeSite("late.invalid"));
        QVERIFY(controller.addSite("late.invalid"));
        QVERIFY(QMetaObject::invokeMethod(&controller, "onHostResolved", Qt::DirectConnection,
                                         Q_ARG(QString, QString("late.invalid")), Q_ARG(QHostInfo, stale)));
        QVERIFY(controller.getCurrentSites().first().second.isEmpty());
        controller.setRouteMode(RouteMode::VpnAllExceptSites);
        QVERIFY(QMetaObject::invokeMethod(&controller, "onHostResolved", Qt::DirectConnection,
                                         Q_ARG(QString, QString("late.invalid")), Q_ARG(QHostInfo, stale)));
        QVERIFY(repository.vpnSites(RouteMode::VpnAllExceptSites).isEmpty());
        controller.addSites({{"replacement.invalid", {"192.0.2.5"}}}, true);
        QVERIFY(QMetaObject::invokeMethod(&controller, "onHostResolved", Qt::DirectConnection,
                                         Q_ARG(QString, QString("late.invalid")), Q_ARG(QHostInfo, stale)));
        QCOMPARE(controller.getCurrentSites().size(), 1);
        QCOMPARE(controller.getCurrentSites().first().first, "replacement.invalid");
    }

    void importChecksEmptyHostsButNotMasksOrIpRules()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        QString error;
        QVERIFY(controller.importSitesFromJson(R"([
            {"hostname":"empty.invalid","ips":[]},
            {"hostname":"saved.invalid","ips":["192.0.2.5"]},
            {"hostname":"*.example.com","ips":[]},
            {"hostname":"192.0.2.7","ips":[]}
        ])", true, error));
        QCOMPARE(controller.siteCheck("empty.invalid").state, State::Resolving);
        QCOMPARE(controller.siteCheck("saved.invalid").state, State::Unchecked);
        QCOMPARE(controller.siteCheck("*.example.com").state, State::Dynamic);
        QCOMPARE(controller.siteCheck("192.0.2.7").state, State::Address);
        IpSplitTunnelingModel model;
        model.setController(&controller);
        model.updateModel(controller.getCurrentSites());
        for (int row = 0; row < model.rowCount(); ++row) {
            const auto index = model.index(row);
            const auto host = model.data(index, IpSplitTunnelingModel::UrlRole).toString();
            const bool hasAddress = host == "saved.invalid" || host == "192.0.2.7";
            QCOMPARE(model.data(index, IpSplitTunnelingModel::CheckSucceededRole).toBool(), hasAddress);
            QVERIFY(!model.data(index, IpSplitTunnelingModel::CheckFailedRole).toBool());
        }
        model.updateModel({{"unchecked.invalid", {}}});
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        controller.checkSite("*.example.com");
        controller.checkSite("192.0.2.7");
        QCOMPARE(controller.siteCheck("*.example.com").lookupId, -1);
        QCOMPARE(controller.siteCheck("192.0.2.7").lookupId, -1);
        controller.removeSites();
        QVERIFY(controller.getCurrentSites().isEmpty());
        QCOMPARE(controller.siteCheck("empty.invalid").state, State::Unchecked);
    }

    void cachedSiteIpsCombineCacheAndSubnets()
    {
        const QVariantMap sites {
            {"video.example", QStringList {"203.0.113.5", "203.0.113.6"}},
            {"*.cdn.example", QStringList {"203.0.113.9"}},
            {"198.51.100.4", QStringList {}},
            {"203.0.113.5", QStringList {}},
            {"not a host!", QStringList {"192.0.2.99"}},
        };
        QStringList ips = amnezia::SplitTunnelRoutePlanner::cachedSiteIps(sites);
        ips.sort();
        QCOMPARE(ips, (QStringList {"198.51.100.4", "203.0.113.5", "203.0.113.6", "203.0.113.9"}));
        QVERIFY(amnezia::SplitTunnelRoutePlanner::cachedSiteIps({}).isEmpty());
    }

    void placeholderAddressesAreFiltered()
    {
        const QStringList stored { "192.0.2.1", "240.0.0.67", "198.51.100.0/24", "240.0.0.0/4", "" };
        QCOMPARE(SecureAppSettingsRepository::siteIpList(QVariant(stored)),
                 (QStringList { "192.0.2.1", "198.51.100.0/24" }));
        const QVariantMap sites {
            { "host.example", QStringList { "192.0.2.1", "240.0.0.67" } },
            { "240.0.0.5", QStringList { } },
        };
        QCOMPARE(amnezia::SplitTunnelRoutePlanner::cachedSiteIps(sites), QStringList { "192.0.2.1" });

        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        IpSplitTunnelingController controller(&repository);
        controller.addSites({ { "filtered.invalid", { "192.0.2.7", "240.0.0.67", "240.0.0.0/4" } } }, true);
        QCOMPARE(controller.getCurrentSites().first().second, QStringList { "192.0.2.7" });
        QCOMPARE(SecureAppSettingsRepository::siteIpList(
                         repository.vpnSites(controller.getRouteMode()).value("filtered.invalid")),
                 QStringList { "192.0.2.7" });
    }

    void routeModeChangeCancelsBackgroundLookups()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        repository.setRouteMode(RouteMode::VpnOnlyForwardSites);
        repository.setSitesSplitTunnelingEnabled(true);
        repository.addVpnSite(RouteMode::VpnOnlyForwardSites, "shared.test", { });
        repository.addVpnSite(RouteMode::VpnAllExceptSites, "shared.test", { "192.0.2.1" });
        IpSplitTunnelingController controller(&repository);
        controller.setVpnConnected(true);
        const QString key = controller.cacheLookupKey(RouteMode::VpnOnlyForwardSites, "shared.test");
        const int lookupId = controller.m_cacheLookups.value(key).lookupId;
        QVERIFY(lookupId >= 0);

        QHostInfo stale;
        stale.setLookupId(lookupId);
        stale.setAddresses({ QHostAddress("192.0.2.50") });
        controller.setRouteMode(RouteMode::VpnAllExceptSites);
        QVERIFY(!controller.m_cacheLookups.contains(key));
        controller.handleCacheLookupResult(RouteMode::VpnOnlyForwardSites, "shared.test", stale);
        QCOMPARE(controller.getCurrentSites().first().second, QStringList { "192.0.2.1" });
        QCOMPARE(controller.siteCheck("shared.test").state, State::Unchecked);
        QCOMPARE(SecureAppSettingsRepository::siteIpList(
                         repository.vpnSites(RouteMode::VpnAllExceptSites).value("shared.test")),
                 QStringList { "192.0.2.1" });
    }

    void retryDelayMatchesDaemonBackoff()
    {
        QCOMPARE(amnezia::SplitTunnelRoutePlanner::dnsRetryDelayMs(0), 5000);
        QCOMPARE(amnezia::SplitTunnelRoutePlanner::dnsRetryDelayMs(1), 10000);
        QCOMPARE(amnezia::SplitTunnelRoutePlanner::dnsRetryDelayMs(7), 600000);
        QCOMPARE(amnezia::SplitTunnelRoutePlanner::dnsRetryDelayMs(20), 600000);
    }

    void backgroundRefreshRetriesUntilSuccessAndUpdatesRow()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        repository.setRouteMode(RouteMode::VpnOnlyForwardSites);
        repository.setSitesSplitTunnelingEnabled(true);
        repository.addVpnSite(RouteMode::VpnOnlyForwardSites, "retry.test", { });
        IpSplitTunnelingController controller(&repository);
        IpSplitTunnelingModel model;
        model.setController(&controller);
        connect(&repository, &SecureAppSettingsRepository::sitesChanged, &model,
                [&] { model.updateModel(controller.getCurrentSites()); });
        model.updateModel(controller.getCurrentSites());
        QSignalSpy sitesChanged(&repository, &SecureAppSettingsRepository::sitesChanged);

        controller.setVpnConnected(true);
        const QString key = controller.cacheLookupKey(RouteMode::VpnOnlyForwardSites, "retry.test");
        QVERIFY(controller.m_cacheLookups.contains(key));
        QVERIFY(controller.m_cacheLookups.value(key).lookupId >= 0);

        QHostInfo failure;
        failure.setError(QHostInfo::HostNotFound);
        failure.setErrorString("Host not found");
        deliverCache(controller, RouteMode::VpnOnlyForwardSites, "retry.test", failure);
        QCOMPARE(controller.siteCheck("retry.test").state, State::Failed);
        QCOMPARE(controller.siteCheck("retry.test").error, QString("Host not found"));
        QCOMPARE(controller.getCurrentSites().first().second, QStringList());
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
        QCOMPARE(controller.m_cacheLookups.value(key).failures, 1);
        QCOMPARE(controller.m_cacheLookups.value(key).lookupId, -1);
        QVERIFY(controller.m_cacheLookups.value(key).nextAttemptAt > QDateTime::currentMSecsSinceEpoch());
        QVERIFY(controller.m_cacheRefreshTimer.isActive());
        QCOMPARE(sitesChanged.count(), 0);

        controller.refreshCachedSiteIps(RouteMode::VpnOnlyForwardSites);
        QCOMPARE(controller.m_cacheLookups.value(key).lookupId, -1);
        controller.m_cacheLookups[key].nextAttemptAt = 0;
        controller.refreshCachedSiteIps(RouteMode::VpnOnlyForwardSites);
        QVERIFY(controller.m_cacheLookups.value(key).lookupId >= 0);

        QHostInfo success;
        success.setAddresses({ QHostAddress("192.0.2.10"), QHostAddress("2001:db8::1") });
        deliverCache(controller, RouteMode::VpnOnlyForwardSites, "retry.test", success);
        QCOMPARE(controller.siteCheck("retry.test").state, State::Resolved);
        QCOMPARE(controller.m_cacheLookups.value(key).failures, 0);
        QVERIFY(controller.m_cacheLookups.value(key).nextAttemptAt > QDateTime::currentMSecsSinceEpoch());
        QTRY_COMPARE_WITH_TIMEOUT(controller.getCurrentSites().first().second, QStringList({ "192.0.2.10" }), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(sitesChanged.count(), 1, 1000);
        QCOMPARE(SecureAppSettingsRepository::siteIpList(
                         repository.vpnSites(RouteMode::VpnOnlyForwardSites).value("retry.test")),
                 QStringList({ "192.0.2.10" }));
        QVERIFY(model.data(model.index(0), IpSplitTunnelingModel::CheckSucceededRole).toBool());
        QVERIFY(!model.data(model.index(0), IpSplitTunnelingModel::CheckFailedRole).toBool());
    }

    void backgroundRefreshBatchesResultsAndKeepsOldIps()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        repository.setRouteMode(RouteMode::VpnAllExceptSites);
        repository.setSitesSplitTunnelingEnabled(true);
        repository.addVpnSite(RouteMode::VpnAllExceptSites, "stale.test", { "192.0.2.1" });
        repository.addVpnSite(RouteMode::VpnAllExceptSites, "second.test", { "192.0.2.2" });
        IpSplitTunnelingController controller(&repository);
        QSignalSpy sitesChanged(&repository, &SecureAppSettingsRepository::sitesChanged);

        controller.setVpnConnected(true);
        const QString staleKey = controller.cacheLookupKey(RouteMode::VpnAllExceptSites, "stale.test");
        const QString secondKey = controller.cacheLookupKey(RouteMode::VpnAllExceptSites, "second.test");
        QVERIFY(controller.m_cacheLookups.value(staleKey).lookupId >= 0);
        QVERIFY(controller.m_cacheLookups.value(secondKey).lookupId >= 0);

        QHostInfo stale;
        stale.setAddresses({ QHostAddress("192.0.2.10") });
        QHostInfo second;
        second.setAddresses({ QHostAddress("192.0.2.20") });
        deliverCache(controller, RouteMode::VpnAllExceptSites, "stale.test", stale);
        deliverCache(controller, RouteMode::VpnAllExceptSites, "second.test", second);
        QTRY_COMPARE_WITH_TIMEOUT(sitesChanged.count(), 1, 1000);

        QStringList staleIps;
        QStringList secondIps;
        for (const auto &site : controller.getCurrentSites()) {
            if (site.first == "stale.test")
                staleIps = site.second;
            if (site.first == "second.test")
                secondIps = site.second;
        }
        QCOMPARE(staleIps, (QStringList { "192.0.2.1", "192.0.2.10" }));
        QCOMPARE(secondIps, (QStringList { "192.0.2.2", "192.0.2.20" }));
        QCOMPARE(SecureAppSettingsRepository::siteIpList(
                         repository.vpnSites(RouteMode::VpnAllExceptSites).value("stale.test")),
                 (QStringList { "192.0.2.1", "192.0.2.10" }));
    }

    void cacheRefreshLimitsConcurrency()
    {
        SecureQSettings settings("SplitTunnelingTests", "Memory", nullptr, false);
        SecureAppSettingsRepository repository(&settings);
        repository.setRouteMode(RouteMode::VpnOnlyForwardSites);
        repository.setSitesSplitTunnelingEnabled(true);
        for (int i = 0; i < 12; ++i) {
            repository.addVpnSite(RouteMode::VpnOnlyForwardSites, QString("host%1.test").arg(i), { });
        }
        IpSplitTunnelingController controller(&repository);
        controller.setVpnConnected(true);
        int inFlight = 0;
        int queued = 0;
        for (const auto &state : controller.m_cacheLookups) {
            if (state.lookupId >= 0)
                ++inFlight;
            if (state.queued)
                ++queued;
        }
        QCOMPARE(inFlight, 8);
        QCOMPARE(queued, 4);
        controller.cancelCacheLookups();
    }
};

QTEST_GUILESS_MAIN(SplitTunnelingTests)
#include "main.moc"
