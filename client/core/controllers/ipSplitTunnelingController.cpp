#include "ipSplitTunnelingController.h"
#include "core/utils/networkUtilities.h"
#include "core/utils/splitTunnelRoutePlanner.h"
#include "core/utils/splitTunnelRule.h"
#include <QDateTime>
#include <QDebug>
#include <QJsonObject>

namespace
{
    constexpr int kMaxConcurrentCacheLookups = 8;
    constexpr int kCacheRefreshIntervalMs = 300000;
    constexpr int kCacheBatchFlushIntervalMs = 50;

    QStringList ipv4Addresses(const QHostInfo &info)
    {
        QStringList ips;
        for (const QHostAddress &addr : info.addresses()) {
            if (addr.protocol() == QAbstractSocket::NetworkLayerProtocol::IPv4Protocol) {
                ips.append(addr.toString());
            }
        }
        ips.removeDuplicates();
        return ips;
    }
}

IpSplitTunnelingController::IpSplitTunnelingController(SecureAppSettingsRepository* appSettingsRepository, QObject* parent)
    : QObject(parent),
      m_appSettingsRepository(appSettingsRepository)
{
    m_currentRouteMode = m_appSettingsRepository->routeMode();
    if (m_currentRouteMode == RouteMode::VpnAllSites) { // for old split tunneling configs
        m_appSettingsRepository->setRouteMode(RouteMode::VpnOnlyForwardSites);
        m_currentRouteMode = RouteMode::VpnOnlyForwardSites;
    }
    fillSites();

    m_cacheRefreshTimer.setSingleShot(true);
    connect(&m_cacheRefreshTimer, &QTimer::timeout, this, [this]() {
        refreshCachedSiteIps(RouteMode::VpnOnlyForwardSites);
        refreshCachedSiteIps(RouteMode::VpnAllExceptSites);
    });
    m_cacheBatchTimer.setSingleShot(true);
    m_cacheBatchTimer.setInterval(kCacheBatchFlushIntervalMs);
    connect(&m_cacheBatchTimer, &QTimer::timeout, this, &IpSplitTunnelingController::flushPendingCacheIps);

    m_failedSitesRecheckTimer.setInterval(60000);
    connect(&m_failedSitesRecheckTimer, &QTimer::timeout, this, [this]() {
        const QStringList failedHosts = m_siteChecks.keys();
        for (const QString &host : failedHosts) {
            if (m_siteChecks.value(host).state == CheckState::Failed) {
                checkSite(host);
            }
        }
        refreshCachedSiteIps(RouteMode::VpnOnlyForwardSites);
        refreshCachedSiteIps(RouteMode::VpnAllExceptSites);
    });
    m_failedSitesRecheckTimer.start();
    refreshCachedSiteIps(RouteMode::VpnAllExceptSites);
}

IpSplitTunnelingController::~IpSplitTunnelingController()
{
    clearChecks();
    cancelCacheLookups();
}

void IpSplitTunnelingController::clearChecks()
{
    for (const SiteCheck &check : m_siteChecks) {
        if (check.lookupId >= 0) {
            QHostInfo::abortHostLookup(check.lookupId);
        }
    }
    m_siteChecks.clear();
}

IpSplitTunnelingController::SiteCheck IpSplitTunnelingController::siteCheck(const QString &hostname) const
{
    const SplitTunnelRule rule = SplitTunnelRule::fromText(hostname);
    if (rule.type() == SplitTunnelRule::Type::IpSubnet) {
        return {CheckState::Address, {}, -1};
    }
    if (rule.isDynamicHostRule()) {
        return {CheckState::Dynamic, {}, -1};
    }
    return m_siteChecks.value(rule.normalizedText());
}

void IpSplitTunnelingController::checkSite(const QString &hostname)
{
    const SplitTunnelRule rule = SplitTunnelRule::fromText(hostname);
    const QString host = rule.normalizedText();
    if (rule.type() != SplitTunnelRule::Type::ExactHost ||
        !m_appSettingsRepository->vpnSites(m_currentRouteMode).contains(host)) {
        return;
    }
    if (m_cacheLookups.value(cacheLookupKey(m_currentRouteMode, host)).lookupId >= 0) {
        return;
    }
    SiteCheck &check = m_siteChecks[host];
    if (check.state == CheckState::Resolving) {
        return;
    }
    check = {CheckState::Resolving, {}, -1};
    check.lookupId = QHostInfo::lookupHost(host, this, [this, host](const QHostInfo &info) {
        onHostResolved(host, info);
    });
    emit siteCheckChanged(host);
}

bool IpSplitTunnelingController::addSiteInternal(const QString &hostname, const QStringList &ips)
{
    QVariantMap existing = m_appSettingsRepository->vpnSites(m_currentRouteMode);
    if (existing.contains(hostname) && ips.isEmpty()) {
        return false;
    }

    for (int i = 0; i < m_sites.size(); i++) {
        if (m_sites[i].first == hostname) {
            bool changed = false;
            for (const QString &ip : ips) {
                if (!ip.isEmpty() && !m_sites[i].second.contains(ip)) {
                    m_sites[i].second.append(ip);
                    changed = true;
                }
            }
            if (!changed) {
                return false;
            }
            m_appSettingsRepository->addVpnSite(m_currentRouteMode, hostname, ips);
            return true;
        }
    }
    m_sites.append(qMakePair(hostname, ips));
    m_appSettingsRepository->addVpnSite(m_currentRouteMode, hostname, ips);
    return true;
}

void IpSplitTunnelingController::addSites(const QMap<QString, QStringList> &sites, bool replaceExisting)
{
    QMap<QString, QStringList> normalizedSites;
    for (auto it = sites.constBegin(); it != sites.constEnd(); ++it) {
        const SplitTunnelRule rule = SplitTunnelRule::fromText(it.key());
        const QString hostname = rule.normalizedText();

        if (!validateHostname(hostname)) {
            qDebug() << hostname << " not look like ip adress or domain name";
            continue;
        }

        QStringList &normalizedIps = normalizedSites[hostname];
        for (const QString &ip : it.value()) {
            const QString normalizedIp = ip.trimmed();
            if (NetworkUtilities::isUsableIPv4Range(normalizedIp) && !normalizedIps.contains(normalizedIp)) {
                normalizedIps.append(normalizedIp);
            }
        }
    }

    if (replaceExisting) {
        clearChecks();
        cancelCacheLookups();
        m_sites.clear();
    }
    for (auto it = normalizedSites.constBegin(); it != normalizedSites.constEnd(); ++it) {
        const QString &hostname = it.key();
        const QStringList &ips = it.value();
        bool found = false;
        for (int i = 0; i < m_sites.size(); i++) {
            if (m_sites[i].first == hostname) {
                for (const QString &ip : ips) {
                    if (!ip.isEmpty() && !m_sites[i].second.contains(ip)) {
                        m_sites[i].second.append(ip);
                    }
                }
                found = true;
                break;
            }
        }
        if (!found) {
            m_sites.append(qMakePair(hostname, ips));
        }
    }
    if (replaceExisting) {
        m_appSettingsRepository->removeAllVpnSites(m_currentRouteMode);
    }
    m_appSettingsRepository->addVpnSites(m_currentRouteMode, normalizedSites);
    for (auto it = normalizedSites.constBegin(); it != normalizedSites.constEnd(); ++it) {
        if (it.value().isEmpty()) {
            checkSite(it.key());
        }
    }
}

bool IpSplitTunnelingController::addSite(const QString &hostname)
{
    const SplitTunnelRule rule = SplitTunnelRule::fromText(hostname);
    QString normalizedHostname = rule.normalizedText();
    
    if (!validateHostname(normalizedHostname)) {
        return false;
    }
    
    if (rule.type() == SplitTunnelRule::Type::IpSubnet || rule.isDynamicHostRule()) {
        processSite(normalizedHostname, {});
        return true;
    }
    
    if (addSiteInternal(normalizedHostname, {})) {
        checkSite(normalizedHostname);
        return true;
    }
    
    return false;
}

bool IpSplitTunnelingController::removeSite(const QString &hostname)
{
    for (int i = 0; i < m_sites.size(); i++) {
        if (m_sites[i].first == hostname) {
            const SiteCheck check = m_siteChecks.take(hostname);
            if (check.lookupId >= 0) {
                QHostInfo::abortHostLookup(check.lookupId);
            }
            m_sites.removeAt(i);
            cancelCacheLookup(m_currentRouteMode, hostname);
            m_appSettingsRepository->removeVpnSite(m_currentRouteMode, hostname);
            return true;
        }
    }
    return false;
}

void IpSplitTunnelingController::removeSites()
{
    clearChecks();
    cancelCacheLookups();
    m_sites.clear();
    m_appSettingsRepository->removeAllVpnSites(m_currentRouteMode);
}

void IpSplitTunnelingController::setRouteMode(RouteMode routeMode)
{
    clearChecks();
    cancelCacheLookups();
    m_currentRouteMode = routeMode;
    fillSites();
    m_appSettingsRepository->setRouteMode(routeMode);
}

void IpSplitTunnelingController::toggleSplitTunneling(bool enabled)
{
    m_appSettingsRepository->setSitesSplitTunnelingEnabled(enabled);
}

RouteMode IpSplitTunnelingController::getRouteMode() const
{
    return m_currentRouteMode;
}

bool IpSplitTunnelingController::isSplitTunnelingEnabled() const
{
    return m_appSettingsRepository->isSitesSplitTunnelingEnabled();
}

QVector<QPair<QString, QStringList>> IpSplitTunnelingController::getCurrentSites() const
{
    return m_sites;
}

void IpSplitTunnelingController::fillSites()
{
    QVariantMap sitesMap = m_appSettingsRepository->vpnSites(m_currentRouteMode);
    QVariantMap normalizedSitesMap;
    m_sites.clear();
    for (auto it = sitesMap.begin(); it != sitesMap.end(); ++it) {
        const SplitTunnelRule rule = SplitTunnelRule::fromText(it.key());
        const QString hostname = rule.normalizedText();

        if (!validateHostname(hostname)) {
            qDebug() << hostname << " not look like ip adress or domain name";
            continue;
        }

        QStringList ips = SecureAppSettingsRepository::siteIpList(normalizedSitesMap.value(hostname));
        for (const QString &ip : SecureAppSettingsRepository::siteIpList(it.value())) {
            const QString normalizedIp = ip.trimmed();
            if (!normalizedIp.isEmpty() && !ips.contains(normalizedIp)) {
                ips.append(normalizedIp);
            }
        }
        normalizedSitesMap.insert(hostname, ips);
    }
    for (auto it = normalizedSitesMap.begin(); it != normalizedSitesMap.end(); ++it) {
        m_sites.append(qMakePair(it.key(), SecureAppSettingsRepository::siteIpList(it.value())));
    }
    if (normalizedSitesMap != sitesMap) {
        QMap<QString, QStringList> normalizedSites;
        for (auto it = normalizedSitesMap.begin(); it != normalizedSitesMap.end(); ++it) {
            normalizedSites.insert(it.key(), SecureAppSettingsRepository::siteIpList(it.value()));
        }
        m_appSettingsRepository->removeAllVpnSites(m_currentRouteMode);
        m_appSettingsRepository->addVpnSites(m_currentRouteMode, normalizedSites);
    }
}

QString IpSplitTunnelingController::normalizeHostname(const QString &hostname) const
{
    QString normalized = hostname;
    normalized.replace("https://", "");
    normalized.replace("http://", "");
    normalized.replace("ftp://", "");

    if (NetworkUtilities::ipAddressWithSubnetRegExp().exactMatch(normalized)) {
        return normalized;
    }

    const QStringList parts = normalized.split("/", Qt::SkipEmptyParts);
    return parts.isEmpty() ? QString() : parts.first();
}

bool IpSplitTunnelingController::validateHostname(const QString &hostname) const
{
    return SplitTunnelRule::fromText(hostname).isValid();
}


void IpSplitTunnelingController::onHostResolved(const QString &hostname, const QHostInfo &hostInfo)
{
    auto it = m_siteChecks.find(hostname);
    if (it == m_siteChecks.end() || it->state != CheckState::Resolving ||
        it->lookupId != hostInfo.lookupId()) {
        return;
    }
    const QStringList allIpv4 = ipv4Addresses(hostInfo);
    qDebug() << "[SplitTunneling] Host resolved:" << hostname
             << "-> adding all IPv4 addresses to list:" << allIpv4;

    const bool success = hostInfo.error() == QHostInfo::NoError && !allIpv4.isEmpty();
    const QString error = success
            ? QString()
            : (hostInfo.error() == QHostInfo::NoError ? tr("No IPv4 addresses returned") : hostInfo.errorString());
    CacheLookupState &cacheState = m_cacheLookups[cacheLookupKey(m_currentRouteMode, hostname)];
    cacheState.lookupId = -1;
    cacheState.queued = false;
    if (success) {
        cacheState.failures = 0;
        cacheState.nextAttemptAt = QDateTime::currentMSecsSinceEpoch() + kCacheRefreshIntervalMs;
        *it = {CheckState::Resolved, {}, -1};
        processSiteAfterResolve(hostname, allIpv4);
    } else {
        ++cacheState.failures;
        cacheState.nextAttemptAt =
                QDateTime::currentMSecsSinceEpoch() + SplitTunnelRoutePlanner::dnsRetryDelayMs(cacheState.failures - 1);
        *it = {CheckState::Failed, error, -1};
    }
    scheduleNextCacheRefresh();
    emit siteCheckChanged(hostname);
}

void IpSplitTunnelingController::processSiteAfterResolve(const QString &hostname, const QStringList &ips)
{
    for (int i = 0; i < m_sites.size(); i++) {
        if (m_sites[i].first == hostname) {
            for (const QString &ip : ips) {
                if (!ip.isEmpty() && !m_sites[i].second.contains(ip)) {
                    m_sites[i].second.append(ip);
                }
            }
            break;
        }
    }
    m_appSettingsRepository->addVpnSite(m_currentRouteMode, hostname, ips);
}

void IpSplitTunnelingController::processSite(const QString &hostname, const QStringList &ips)
{
    addSiteInternal(hostname, ips);
}

void IpSplitTunnelingController::setVpnConnected(bool connected)
{
    m_vpnConnected = connected;
    if (connected) {
        refreshCachedSiteIps(RouteMode::VpnOnlyForwardSites);
        refreshCachedSiteIps(RouteMode::VpnAllExceptSites);
    } else {
        scheduleNextCacheRefresh();
    }
}

bool IpSplitTunnelingController::canRefreshCacheHost(RouteMode mode, const QString &host) const
{
    if (!m_appSettingsRepository->isSitesSplitTunnelingEnabled()) {
        return false;
    }
    const QVariantMap sites = m_appSettingsRepository->vpnSites(mode);
    const auto it = sites.constFind(host);
    if (it == sites.constEnd()) {
        return false;
    }
    if (mode == RouteMode::VpnOnlyForwardSites) {
        return m_vpnConnected;
    }
    return m_vpnConnected || m_appSettingsRepository->siteIpList(it.value()).isEmpty();
}

QString IpSplitTunnelingController::cacheLookupKey(RouteMode mode, const QString &host) const
{
    return QString::number(static_cast<int>(mode)) + QChar('/') + host;
}

void IpSplitTunnelingController::refreshCachedSiteIps(RouteMode mode)
{
    if (!m_appSettingsRepository->isSitesSplitTunnelingEnabled()) {
        return;
    }
    const QVariantMap sites = m_appSettingsRepository->vpnSites(mode);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = sites.constBegin(); it != sites.constEnd(); ++it) {
        const SplitTunnelRule rule = SplitTunnelRule::fromText(it.key());
        if (rule.type() != SplitTunnelRule::Type::ExactHost) {
            continue;
        }
        const QString host = rule.normalizedText();
        if (!canRefreshCacheHost(mode, host)) {
            continue;
        }
        CacheLookupState &state = m_cacheLookups[cacheLookupKey(mode, host)];
        if (state.lookupId >= 0 || state.queued || state.nextAttemptAt > now) {
            continue;
        }
        if (mode == m_currentRouteMode && m_siteChecks.value(host).state == CheckState::Resolving) {
            continue;
        }
        state.queued = true;
        m_cacheLookupQueue.append({ mode, host });
    }
    pumpCacheLookupQueue();
    scheduleNextCacheRefresh();
}

void IpSplitTunnelingController::pumpCacheLookupQueue()
{
    while (m_cacheLookupsPending < kMaxConcurrentCacheLookups && !m_cacheLookupQueue.isEmpty()) {
        const CacheLookupTarget target = m_cacheLookupQueue.takeFirst();
        const QString key = cacheLookupKey(target.mode, target.host);
        auto stateIt = m_cacheLookups.find(key);
        if (stateIt == m_cacheLookups.end()) {
            continue;
        }
        stateIt->queued = false;
        if (stateIt->lookupId >= 0 || !canRefreshCacheHost(target.mode, target.host)
            || stateIt->nextAttemptAt > QDateTime::currentMSecsSinceEpoch()) {
            continue;
        }
        if (target.mode == m_currentRouteMode && m_siteChecks.value(target.host).state == CheckState::Resolving) {
            continue;
        }
        const int lookupId = QHostInfo::lookupHost(target.host, this, [this, target](const QHostInfo &info) {
            handleCacheLookupResult(target.mode, target.host, info);
        });
        if (lookupId < 0) {
            CacheLookupState &state = m_cacheLookups[key];
            ++state.failures;
            state.nextAttemptAt =
                    QDateTime::currentMSecsSinceEpoch() + SplitTunnelRoutePlanner::dnsRetryDelayMs(state.failures - 1);
            continue;
        }
        m_cacheLookups[key].lookupId = lookupId;
        ++m_cacheLookupsPending;
    }
}

void IpSplitTunnelingController::handleCacheLookupResult(RouteMode mode, const QString &host, const QHostInfo &info)
{
    const QString key = cacheLookupKey(mode, host);
    auto stateIt = m_cacheLookups.find(key);
    if (stateIt == m_cacheLookups.end() || stateIt->lookupId < 0 || stateIt->lookupId != info.lookupId()) {
        return;
    }
    stateIt->lookupId = -1;
    if (m_cacheLookupsPending > 0) {
        --m_cacheLookupsPending;
    }
    if (canRefreshCacheHost(mode, host)) {
        const QStringList ips = ipv4Addresses(info);
        const bool success = info.error() == QHostInfo::NoError && !ips.isEmpty();
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (success) {
            stateIt->failures = 0;
            stateIt->nextAttemptAt = now + kCacheRefreshIntervalMs;
            queueResolvedCacheIps(mode, host, ips);
            if (mode == m_currentRouteMode) {
                updateSiteCheckFromCache(host, true, QString());
            }
        } else {
            ++stateIt->failures;
            stateIt->nextAttemptAt = now + SplitTunnelRoutePlanner::dnsRetryDelayMs(stateIt->failures - 1);
            if (mode == m_currentRouteMode) {
                const QString error =
                        info.error() == QHostInfo::NoError ? tr("No IPv4 addresses returned") : info.errorString();
                updateSiteCheckFromCache(host, false, error);
            }
        }
    }
    pumpCacheLookupQueue();
    scheduleNextCacheRefresh();
}

void IpSplitTunnelingController::scheduleNextCacheRefresh()
{
    qint64 earliest = 0;
    for (auto it = m_cacheLookups.constBegin(); it != m_cacheLookups.constEnd(); ++it) {
        if (it->lookupId >= 0 || it->queued || it->nextAttemptAt <= 0) {
            continue;
        }
        const int separator = it.key().indexOf('/');
        if (separator <= 0) {
            continue;
        }
        bool ok = false;
        const int modeValue = it.key().left(separator).toInt(&ok);
        if (!ok) {
            continue;
        }
        const RouteMode mode = static_cast<RouteMode>(modeValue);
        const QString host = it.key().mid(separator + 1);
        if (!canRefreshCacheHost(mode, host)) {
            continue;
        }
        if (mode == m_currentRouteMode && m_siteChecks.value(host).state == CheckState::Resolving) {
            continue;
        }
        if (earliest == 0 || it->nextAttemptAt < earliest) {
            earliest = it->nextAttemptAt;
        }
    }
    if (earliest == 0) {
        m_cacheRefreshTimer.stop();
        return;
    }
    const qint64 delay = qMax<qint64>(100, earliest - QDateTime::currentMSecsSinceEpoch());
    m_cacheRefreshTimer.start(static_cast<int>(qMin<qint64>(delay, 600000)));
}

void IpSplitTunnelingController::queueResolvedCacheIps(RouteMode mode, const QString &host, const QStringList &ips)
{
    if (ips.isEmpty()) {
        return;
    }
    QStringList &pending = m_pendingCacheIps[mode][host];
    for (const QString &ip : ips) {
        if (!pending.contains(ip)) {
            pending.append(ip);
        }
    }
    if (!m_cacheBatchTimer.isActive()) {
        m_cacheBatchTimer.start();
    }
}

void IpSplitTunnelingController::flushPendingCacheIps()
{
    if (m_pendingCacheIps.isEmpty()) {
        return;
    }
    const auto pending = m_pendingCacheIps;
    m_pendingCacheIps.clear();
    for (auto modeIt = pending.constBegin(); modeIt != pending.constEnd(); ++modeIt) {
        const RouteMode mode = modeIt.key();
        QMap<QString, QStringList> updates;
        for (auto hostIt = modeIt.value().constBegin(); hostIt != modeIt.value().constEnd(); ++hostIt) {
            const QString &host = hostIt.key();
            if (!m_appSettingsRepository->vpnSites(mode).contains(host)) {
                continue;
            }
            updates.insert(host, hostIt.value());
            if (mode == m_currentRouteMode) {
                for (auto &site : m_sites) {
                    if (site.first == host) {
                        for (const QString &ip : hostIt.value()) {
                            if (!site.second.contains(ip)) {
                                site.second.append(ip);
                            }
                        }
                        break;
                    }
                }
            }
        }
        if (!updates.isEmpty()) {
            m_appSettingsRepository->addVpnSites(mode, updates);
        }
    }
}

void IpSplitTunnelingController::updateSiteCheckFromCache(const QString &host, bool success, const QString &error)
{
    if (!m_appSettingsRepository->vpnSites(m_currentRouteMode).contains(host)) {
        return;
    }
    auto it = m_siteChecks.find(host);
    if (it != m_siteChecks.end() && it->state == CheckState::Resolving) {
        return;
    }
    if (success) {
        m_siteChecks[host] = { CheckState::Resolved, { }, -1 };
    } else {
        m_siteChecks[host] = { CheckState::Failed, error, -1 };
    }
    emit siteCheckChanged(host);
}

void IpSplitTunnelingController::cancelCacheLookup(RouteMode mode, const QString &host)
{
    const QString key = cacheLookupKey(mode, host);
    auto it = m_cacheLookups.find(key);
    if (it == m_cacheLookups.end()) {
        return;
    }
    if (it->lookupId >= 0) {
        QHostInfo::abortHostLookup(it->lookupId);
        if (m_cacheLookupsPending > 0) {
            --m_cacheLookupsPending;
        }
    }
    m_cacheLookups.erase(it);
    for (int i = m_cacheLookupQueue.size() - 1; i >= 0; --i) {
        if (m_cacheLookupQueue.at(i).mode == mode && m_cacheLookupQueue.at(i).host == host) {
            m_cacheLookupQueue.removeAt(i);
        }
    }
    m_pendingCacheIps[mode].remove(host);
    pumpCacheLookupQueue();
    scheduleNextCacheRefresh();
}

void IpSplitTunnelingController::cancelCacheLookups()
{
    m_cacheRefreshTimer.stop();
    m_cacheBatchTimer.stop();
    for (auto it = m_cacheLookups.constBegin(); it != m_cacheLookups.constEnd(); ++it) {
        if (it->lookupId >= 0) {
            QHostInfo::abortHostLookup(it->lookupId);
        }
    }
    m_cacheLookups.clear();
    m_cacheLookupQueue.clear();
    m_cacheLookupsPending = 0;
    m_pendingCacheIps.clear();
}

bool IpSplitTunnelingController::importSitesFromJson(const QByteArray& jsonData, bool replaceExisting, QString &errorMessage)
{
    QJsonParseError parseError;
    QJsonDocument jsonDocument = QJsonDocument::fromJson(jsonData, &parseError);
    
    if (parseError.error != QJsonParseError::NoError) {
        errorMessage = tr("Failed to parse JSON data: %1").arg(parseError.errorString());
        return false;
    }
    
    if (!jsonDocument.isArray()) {
        errorMessage = tr("The JSON data is not an array");
        return false;
    }
    
    QJsonArray jsonArray = jsonDocument.array();
    QMap<QString, QStringList> sites;
    
    for (auto jsonValue : jsonArray) {
        QJsonObject jsonObject = jsonValue.toObject();
        QString hostname = jsonObject.value("hostname").toString("").trimmed();

        QStringList ips;
        if (jsonObject.value("ips").isArray()) {
            const QJsonArray ipsArray = jsonObject.value("ips").toArray();
            for (const auto &ipValue : ipsArray) {
                ips.append(ipValue.toString());
            }
        }
        const QString singleIp = jsonObject.value("ip").toString("");
        if (!singleIp.isEmpty()) {
            ips.append(singleIp);
        }
        ips.removeAll(QString());
        ips.removeDuplicates();
        
        const SplitTunnelRule rule = SplitTunnelRule::fromText(hostname);
        const QString normalizedHostname = rule.normalizedText();
        
        if (!validateHostname(normalizedHostname)) {
            qDebug() << normalizedHostname << " not look like ip adress or domain name";
            continue;
        }
        
        sites.insert(normalizedHostname, ips);
    }
    
    addSites(sites, replaceExisting);
    
    return true;
}

QByteArray IpSplitTunnelingController::exportSitesToJson() const
{
    QVector<QPair<QString, QStringList>> sites = getCurrentSites();
    QJsonArray jsonArray;
    
    for (const auto &site : sites) {
        QJsonObject jsonObject;
        jsonObject["hostname"] = site.first;

        QJsonArray ipsArray;
        for (const QString &ip : site.second) {
            ipsArray.append(ip);
        }
        jsonObject["ips"] = ipsArray;
        // Keep the legacy "ip" field (first address) for backward compatibility.
        jsonObject["ip"] = site.second.isEmpty() ? QString() : site.second.first();

        jsonArray.append(jsonObject);
    }
    
    QJsonDocument jsonDocument(jsonArray);
    return jsonDocument.toJson();
}
