#ifndef IPSPLITTUNNELINGCONTROLLER_H
#define IPSPLITTUNNELINGCONTROLLER_H

#include <QObject>
#include <QTimer>
#include <QVector>
#include <QMap>
#include <QPair>
#include <QStringList>
#include <QJsonDocument>
#include <QJsonArray>
#include <QHostInfo>

#include "core/utils/errorCodes.h"
#include "core/utils/routeModes.h"
#include "core/utils/commonStructs.h"
#include "core/repositories/secureAppSettingsRepository.h"

using namespace amnezia;

class IpSplitTunnelingController : public QObject
{
    Q_OBJECT

public:
    enum class CheckState { Unchecked, Resolving, Resolved, Failed, Dynamic, Address };
    struct SiteCheck {
        CheckState state = CheckState::Unchecked;
        QString error;
        int lookupId = -1;
    };

    explicit IpSplitTunnelingController(SecureAppSettingsRepository* appSettingsRepository, QObject* parent = nullptr);
    ~IpSplitTunnelingController() override;

    bool addSite(const QString &hostname);
    void addSites(const QMap<QString, QStringList> &sites, bool replaceExisting);
    bool removeSite(const QString &hostname);
    void removeSites();
    void setRouteMode(RouteMode routeMode);
    void toggleSplitTunneling(bool enabled);

    RouteMode getRouteMode() const;
    bool isSplitTunnelingEnabled() const;
    QVector<QPair<QString, QStringList>> getCurrentSites() const;

    bool importSitesFromJson(const QByteArray& jsonData, bool replaceExisting, QString &errorMessage);
    QByteArray exportSitesToJson() const;
    SiteCheck siteCheck(const QString &hostname) const;
    void checkSite(const QString &hostname);
    void setVpnConnected(bool connected);

signals:
    void siteCheckChanged(const QString &hostname);

private slots:
    void onHostResolved(const QString &hostname, const QHostInfo &hostInfo);

private:
    struct CacheLookupState
    {
        int failures = 0;
        qint64 nextAttemptAt = 0;
        int lookupId = -1;
        bool queued = false;
    };
    struct CacheLookupTarget
    {
        RouteMode mode = RouteMode::VpnAllSites;
        QString host;
    };

    friend class SplitTunnelingTests;

    void fillSites();
    bool addSiteInternal(const QString &hostname, const QStringList &ips);
    QString normalizeHostname(const QString &hostname) const;
    bool validateHostname(const QString &hostname) const;
    void processSiteAfterResolve(const QString &hostname, const QStringList &ips);
    void processSite(const QString &hostname, const QStringList &ips);
    void refreshCachedSiteIps(RouteMode mode);
    bool canRefreshCacheHost(RouteMode mode, const QString &host) const;
    QString cacheLookupKey(RouteMode mode, const QString &host) const;
    void pumpCacheLookupQueue();
    void handleCacheLookupResult(RouteMode mode, const QString &host, const QHostInfo &info);
    void scheduleNextCacheRefresh();
    void queueResolvedCacheIps(RouteMode mode, const QString &host, const QStringList &ips);
    void flushPendingCacheIps();
    void updateSiteCheckFromCache(const QString &host, bool success, const QString &error);
    void cancelCacheLookup(RouteMode mode, const QString &host);
    void cancelCacheLookups();
    void clearChecks();

    SecureAppSettingsRepository* m_appSettingsRepository;
    RouteMode m_currentRouteMode;
    QVector<QPair<QString, QStringList>> m_sites;
    QMap<QString, SiteCheck> m_siteChecks;
    QMap<QString, CacheLookupState> m_cacheLookups;
    QVector<CacheLookupTarget> m_cacheLookupQueue;
    int m_cacheLookupsPending = 0;
    QMap<RouteMode, QMap<QString, QStringList>> m_pendingCacheIps;
    QTimer m_cacheRefreshTimer;
    QTimer m_cacheBatchTimer;
    QTimer m_failedSitesRecheckTimer;
    bool m_vpnConnected = false;
};

#endif // IPSPLITTUNNELINGCONTROLLER_H

