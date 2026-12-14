/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "daemon.h"

#include <QCoreApplication>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaEnum>
#include <QTimer>

#include "core/utils/splitTunnelRoutePlanner.h"
#include "core/utils/splitTunnelRule.h"
#include "killswitch.h"
#include "leakdetector.h"
#include "logger.h"

constexpr const char* JSON_ALLOWEDIPADDRESSRANGES = "allowedIPAddressRanges";
constexpr int HANDSHAKE_POLL_MSEC = 250;

namespace {

Logger logger("Daemon");

Daemon* s_daemon = nullptr;

bool peerKeysMatch(const QString& lhs, const QString& rhs) {
  const QByteArray lhsKey = QByteArray::fromBase64(lhs.toUtf8());
  const QByteArray rhsKey = QByteArray::fromBase64(rhs.toUtf8());
  return lhsKey.size() == 32 && lhsKey == rhsKey;
}

}  // namespace

Daemon::Daemon(QObject* parent) : QObject(parent) {
  MZ_COUNT_CTOR(Daemon);

  logger.debug() << "Daemon created";

  Q_ASSERT(s_daemon == nullptr);
  s_daemon = this;

  m_handshakeTimer.setSingleShot(true);
  connect(&m_handshakeTimer, &QTimer::timeout, this, &Daemon::checkHandshake);

  m_splitTunnelDnsRetryTimer.setSingleShot(true);
  connect(&m_splitTunnelDnsRetryTimer, &QTimer::timeout, this, [this]() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList hosts;
    for (auto it = m_splitTunnelDnsRetryDueAt.begin(); it != m_splitTunnelDnsRetryDueAt.end();) {
      if (it.value() <= now) {
        hosts.append(it.key());
        it = m_splitTunnelDnsRetryDueAt.erase(it);
      } else {
        ++it;
      }
    }
    if (!hosts.isEmpty()) {
      refreshSplitTunnelDnsRoutes(hosts);
    }
    scheduleSplitTunnelDnsRetry();
  });
}

Daemon::~Daemon() {
  MZ_COUNT_DTOR(Daemon);

  logger.debug() << "Daemon released";

  Q_ASSERT(s_daemon == this);
  s_daemon = nullptr;
}

// static
Daemon* Daemon::instance() {
  Q_ASSERT(s_daemon);
  return s_daemon;
}

bool Daemon::activate(const InterfaceConfig& config) {
  Q_ASSERT(wgutils() != nullptr);

  // There are 3 possible scenarios in which this method is called:
  //
  // 1. the VPN is off: the method tries to enable the VPN.
  // 2. the VPN is on and the platform doesn't support the server-switching:
  //    this method calls deactivate() and then it continues as 1.
  // 3. the VPN is on and the platform supports the server-switching: this
  //    method calls switchServer().
  //
  // At the end, if the activation succeds, the `connected` signal is emitted.
  // If the activation abort's for any reason `the `activationFailure` signal is
  // emitted.
  logger.debug() << "Activating interface";
  auto emit_failure_guard = qScopeGuard([this] { emit activationFailure(); });

  if (m_connections.contains(config.m_hopType)) {
    if (supportServerSwitching(config)) {
      logger.debug() << "Already connected. Server switching supported.";

      if (!switchServer(config)) {
        return false;
      }

      if (!dnsutils()->restoreResolvers()) {
        return false;
      }

      if (!maybeUpdateResolvers(config)) {
        return false;
      }

      bool status = run(Switch, config);
      logger.debug() << "Connection status:" << status;
      if (status) {
        m_connections[config.m_hopType] = ConnectionState(config);
        m_handshakeTimer.start(HANDSHAKE_POLL_MSEC);
        emit_failure_guard.dismiss();
        return true;
      }
      return false;
    }

    logger.warning() << "Already connected. Server switching not supported.";
    if (!deactivate(false)) {
      return false;
    }

    Q_ASSERT(!m_connections.contains(config.m_hopType));
    if (activate(config)) {
      emit_failure_guard.dismiss();
      return true;
    }
    return false;
  }

  prepareActivation(config);

  // Bring up the wireguard interface if not already done.
  if (!wgutils()->interfaceExists()) {
    // Create the interface.
    if (!wgutils()->addInterface(config)) {
      logger.error() << "Interface creation failed.";
      return false;
    }
  }

  // Bring the interface up.
  if (supportIPUtils()) {
    if (!iputils()->addInterfaceIPs(config)) {
      logger.error() << "VPN activation failed while assigning tunnel addresses";
      return false;
    }
    if (!iputils()->setMTUAndUp(config)) {
      logger.error() << "VPN activation failed while bringing the interface up";
      return false;
    }
  }

  // Add the peer to this interface.
  if (!wgutils()->updatePeer(config)) {
    logger.error() << "Peer creation failed.";
    return false;
  }

  if (!maybeUpdateResolvers(config)) {
    logger.error() << "VPN activation failed while configuring DNS";
    return false;
  }

  // set routing
  for (const IPAddress& ip : config.m_allowedIPAddressRanges) {
    if (!wgutils()->updateRoutePrefix(ip)) {
      logger.debug() << "Routing configuration failed for" << ip.toString();
      return false;
    }
  }

  bool status = run(Up, config);
  logger.debug() << "Connection status:" << status;
  if (status) {
    m_connections[config.m_hopType] = ConnectionState(config);
    m_handshakeTimer.start(HANDSHAKE_POLL_MSEC);
    emit_failure_guard.dismiss();
    return true;
  }
  return false;
}

bool Daemon::maybeUpdateResolvers(const InterfaceConfig& config) {
  if ((config.m_hopType == InterfaceConfig::MultiHopExit) ||
      (config.m_hopType == InterfaceConfig::SingleHop)) {
    QList<QHostAddress> resolvers;
    resolvers.append(QHostAddress(config.m_primaryDnsServer));
    if (!config.m_secondaryDnsServer.isEmpty()) {
        resolvers.append(QHostAddress(config.m_secondaryDnsServer));
    }

    // If the DNS is not the Gateway, it's a user defined DNS
    // thus, not add any other :)
    if (config.m_primaryDnsServer == config.m_serverIpv4Gateway) {
      resolvers.append(QHostAddress(config.m_serverIpv6Gateway));
    }

    if (!dnsutils()->updateResolvers(wgutils()->interfaceName(), resolvers)) {
      return false;
    }
  }

  return true;
}

// static
bool Daemon::parseStringList(const QJsonObject& obj, const QString& name,
                             QStringList& list) {
  if (obj.contains(name)) {
    QJsonValue value = obj.value(name);
    if (!value.isArray()) {
      logger.error() << name << "is not an array";
      return false;
    }
    QJsonArray array = value.toArray();
    for (const QJsonValue& i : array) {
      if (!i.isString()) {
        logger.error() << name << "must contain only strings";
        return false;
      }
      list.append(i.toString());
    }
  }
  return true;
}

bool Daemon::addExclusionRoute(const IPAddress& prefix) {
  if (m_excludedAddrSet.contains(prefix)) {
    m_excludedAddrSet[prefix]++;
    return true;
  }
  if (!wgutils()->addExclusionRoute(prefix)) {
    return false;
  }
  m_excludedAddrSet[prefix] = 1;
  return true;
}

bool Daemon::delExclusionRoute(const IPAddress& prefix) {
  Q_ASSERT(m_excludedAddrSet.contains(prefix));
  if (m_excludedAddrSet[prefix] > 1) {
    m_excludedAddrSet[prefix]--;
    return true;
  }
  m_excludedAddrSet.remove(prefix);
  return wgutils()->deleteExclusionRoute(prefix);
}

// static
bool Daemon::parseConfig(const QJsonObject& obj, InterfaceConfig& config) {
#define GETVALUE(name, where, jsontype)                           \
  if (!obj.contains(name)) {                                      \
    logger.debug() << name << " missing in the jsonConfig input"; \
    return false;                                                 \
  } else {                                                        \
    QJsonValue value = obj.value(name);                           \
    if (value.type() != QJsonValue::jsontype) {                   \
      logger.error() << name << " is not a " #jsontype;           \
      return false;                                               \
    }                                                             \
    where = value.to##jsontype();                                 \
  }

  GETVALUE("privateKey", config.m_privateKey, String);
  GETVALUE("serverPublicKey", config.m_serverPublicKey, String);
  GETVALUE("serverPort", config.m_serverPort, Double);

  config.m_serverPskKey = obj.value("serverPskKey").toString();

  if (!obj.contains("deviceMTU") || obj.value("deviceMTU").toString().toInt() == 0)
  {
    config.m_deviceMTU = 1420;
  } else {
    config.m_deviceMTU = obj.value("deviceMTU").toString().toInt();
#ifdef Q_OS_WINDOWS
// For Windows min MTU value is 1280 (the smallest MTU legal with IPv6).
    if (config.m_deviceMTU < 1280) {
      config.m_deviceMTU = 1280;
    }
#endif
  }

  config.m_persistentKeepalive = obj.value("persistentKeepalive").toString();

  config.m_deviceIpv4Address = obj.value("deviceIpv4Address").toString();
  config.m_deviceIpv6Address = obj.value("deviceIpv6Address").toString();
#ifdef Q_OS_MACOS
  config.m_deviceIpv6Address = QString();
#endif
  if (config.m_deviceIpv4Address.isNull() &&
      config.m_deviceIpv6Address.isNull()) {
    logger.warning() << "no device addresses found in jsonConfig input";
    return false;
  }
  config.m_serverIpv4AddrIn = obj.value("serverIpv4AddrIn").toString();
  config.m_serverIpv6AddrIn = obj.value("serverIpv6AddrIn").toString();
  if (config.m_serverIpv4AddrIn.isNull() &&
      config.m_serverIpv6AddrIn.isNull()) {
    logger.error() << "no server addresses found in jsonConfig input";
    return false;
  }
  config.m_serverIpv4Gateway = obj.value("serverIpv4Gateway").toString();
  config.m_serverIpv6Gateway = obj.value("serverIpv6Gateway").toString();

  if (!obj.contains("primaryDnsServer")) {
    config.m_primaryDnsServer = QString();
  } else {
    QJsonValue value = obj.value("primaryDnsServer");
    if (!value.isString()) {
      logger.error() << "dnsServer is not a string";
      return false;
    }
    config.m_primaryDnsServer = value.toString();
  }

  if (!obj.contains("secondaryDnsServer")) {
    config.m_secondaryDnsServer = QString();
  } else {
    QJsonValue value = obj.value("secondaryDnsServer");
    if (!value.isString()) {
      logger.error() << "dnsServer is not a string";
      return false;
    }
    config.m_secondaryDnsServer = value.toString();
  }

  GETVALUE("protocol", config.m_protocolName, String);

  if (!obj.contains("hopType")) {
    config.m_hopType = InterfaceConfig::SingleHop;
  } else {
    QJsonValue value = obj.value("hopType");
    if (!value.isString()) {
      logger.error() << "hopType is not a string";
      return false;
    }

    bool okay;
    QByteArray vdata = value.toString().toUtf8();
    QMetaEnum meta = QMetaEnum::fromType<InterfaceConfig::HopType>();
    config.m_hopType =
        InterfaceConfig::HopType(meta.keyToValue(vdata.constData(), &okay));
    if (!okay) {
      logger.error() << "hopType" << value.toString() << "is not valid";
      return false;
    }
  }

  if (!obj.contains(JSON_ALLOWEDIPADDRESSRANGES)) {
    logger.error() << JSON_ALLOWEDIPADDRESSRANGES
                   << "missing in the jsonconfig input";
    return false;
  } else {
    QJsonValue value = obj.value(JSON_ALLOWEDIPADDRESSRANGES);
    if (!value.isArray()) {
      logger.error() << JSON_ALLOWEDIPADDRESSRANGES << "is not an array";
      return false;
    }

    QJsonArray array = value.toArray();
    for (const QJsonValue& i : array) {
      if (!i.isObject()) {
        logger.error() << JSON_ALLOWEDIPADDRESSRANGES
                       << "must contain only objects";
        return false;
      }

      QJsonObject ipObj = i.toObject();

      QJsonValue address = ipObj.value("address");
      if (!address.isString()) {
        logger.error() << JSON_ALLOWEDIPADDRESSRANGES
                       << "objects must have a string address";
        return false;
      }

      QJsonValue range = ipObj.value("range");
      if (!range.isDouble()) {
        logger.error() << JSON_ALLOWEDIPADDRESSRANGES
                       << "object must have a numberic range";
        return false;
      }

      QJsonValue isIpv6 = ipObj.value("isIpv6");
      if (!isIpv6.isBool()) {
        logger.error() << JSON_ALLOWEDIPADDRESSRANGES
                       << "object must have a boolean isIpv6";
        return false;
      }

      const QHostAddress hostAddress(address.toString());
#ifdef Q_OS_MACOS
      if (hostAddress.protocol() == QAbstractSocket::IPv6Protocol) {
        continue;
      }
#endif
      config.m_allowedIPAddressRanges.append(IPAddress(hostAddress, range.toInt()));
    }

    // Sort allowed IPs by decreasing prefix length.
    std::sort(config.m_allowedIPAddressRanges.begin(),
              config.m_allowedIPAddressRanges.end(),
              [&](const IPAddress& a, const IPAddress& b) -> bool {
                return a.prefixLength() > b.prefixLength();
              });
  }

  if (!parseStringList(obj, "excludedAddresses", config.m_excludedAddresses)) {
    return false;
  }
  if (!parseStringList(obj, "splitTunnelDnsRules",
                       config.m_splitTunnelDnsRules)) {
    return false;
  }
  if (!parseStringList(obj, "vpnDisabledApps", config.m_vpnDisabledApps)) {
    return false;
  }
  if (!parseStringList(obj, "allowedDnsServers", config.m_allowedDnsServers)) {
    return false;
  }

  config.m_killSwitchEnabled = QVariant(obj.value("killSwitchOption").toString()).toBool();

  if (const auto jc = obj.value("Jc"); !jc.isUndefined()) {
    config.m_junkPacketCount = jc.toString();
  }
  if (const auto jmin = obj.value("Jmin"); !jmin.isUndefined()) {
    config.m_junkPacketMinSize = jmin.toString();
  }
  if (const auto jmax = obj.value("Jmax"); !jmax.isUndefined()) {
    config.m_junkPacketMaxSize = jmax.toString();
  }
  if (const auto s1 = obj.value("S1"); !s1.isUndefined()) {
    config.m_initPacketJunkSize = s1.toString();
  }
  if (const auto s2 = obj.value("S2"); !s2.isUndefined()) {
    config.m_responsePacketJunkSize = s2.toString();
  }
  if (const auto s3 = obj.value("S3"); !s3.isUndefined()) {
    config.m_cookieReplyPacketJunkSize = s3.toString();
  }
  if (const auto s4 = obj.value("S4"); !s4.isUndefined()) {
    config.m_transportPacketJunkSize = s4.toString();
  }

  if (const auto h1 = obj.value("H1"); !h1.isUndefined()) {
    config.m_initPacketMagicHeader = h1.toString();
  }
  if (const auto h2 = obj.value("H2"); !h2.isUndefined()) {
    config.m_responsePacketMagicHeader = h2.toString();
  }
  if (const auto h3 = obj.value("H3"); !h3.isUndefined()) {
    config.m_underloadPacketMagicHeader = h3.toString();
  }
  if (const auto h4 = obj.value("H4"); !h4.isUndefined()) {
    config.m_transportPacketMagicHeader = h4.toString();
  }

  if (const auto i1 = obj.value("I1"); !i1.isUndefined()) {
    config.m_specialJunk["I1"] = i1.toString();
  }
  if (const auto i2 = obj.value("I2"); !i2.isUndefined()) {
    config.m_specialJunk["I2"] = i2.toString();
  }
  if (const auto i3 = obj.value("I3"); !i3.isUndefined()) {
    config.m_specialJunk["I3"] = i3.toString();
  }
  if (const auto i4 = obj.value("I4"); !i4.isUndefined()) {
    config.m_specialJunk["I4"] = i4.toString();
  }
  if (const auto i5 = obj.value("I5"); !i5.isUndefined()) {
    config.m_specialJunk["I5"] = i5.toString();
  }

  if (const auto headerProtectionKey = obj.value("HeaderProtectionKey"); !headerProtectionKey.isUndefined()) {
    config.m_headerProtectionKey = headerProtectionKey.toString();
  }
  if (const auto contentPaddingAddition = obj.value("ContentPaddingAddition"); !contentPaddingAddition.isUndefined()) {
    config.m_contentPaddingAddition = contentPaddingAddition.toString();
  }
  if (const auto rekeyAfterTime = obj.value("RekeyAfterTime"); !rekeyAfterTime.isUndefined()) {
    config.m_rekeyAfterTime = rekeyAfterTime.toString();
  }
  if (const auto rekeyTimeout = obj.value("RekeyTimeout"); !rekeyTimeout.isUndefined()) {
    config.m_rekeyTimeout = rekeyTimeout.toString();
  }
  if (const auto rejectAfterTime = obj.value("RejectAfterTime"); !rejectAfterTime.isUndefined()) {
    config.m_rejectAfterTime = rejectAfterTime.toString();
  }
  if (const auto keepaliveTimeout = obj.value("KeepaliveTimeout"); !keepaliveTimeout.isUndefined()) {
    config.m_keepaliveTimeout = keepaliveTimeout.toString();
  }
  if (const auto maxHandshakeAttempts = obj.value("MaxHandshakeAttempts"); !maxHandshakeAttempts.isUndefined()) {
    config.m_maxHandshakeAttempts = maxHandshakeAttempts.toString();
  }
  if (const auto randomTrailers = obj.value("RandomTrailers"); !randomTrailers.isUndefined()) {
    config.m_randomTrailers = randomTrailers.toString();
  }
  if (const auto disableCookies = obj.value("DisableCookies"); !disableCookies.isUndefined()) {
    config.m_disableCookies = disableCookies.toString();
  }

  return true;
}

bool Daemon::deactivate(bool emitSignals) {
  Q_ASSERT(wgutils() != nullptr);

  // Deactivate the main interface.
  if (!m_connections.isEmpty()) {
    const ConnectionState& state = m_connections.first();
    if (!run(Down, state.m_config)) {
      return false;
    }
  }

  // Tear down the daemon-side split-tunnel DNS pipeline before restoring
  // resolvers so its routes are removed and in-flight resolves are obsoleted.
  m_splitTunnelDnsKillSwitchEnabled = false;
  m_handshakeTimer.stop();
  ++m_splitTunnelDnsGeneration;
  resetSplitTunnelDnsRetry();
  clearSplitTunnelDnsRoutes();
  m_splitTunnelDnsResolveHosts.clear();
  // Cleanup DNS
  if (!dnsutils()->restoreResolvers()) {
    logger.warning() << "Failed to restore DNS resolvers.";
  }
  dnsutils()->configureSplitTunnelRules({});

  // Cleanup peers and routing
  for (const ConnectionState& state : m_connections) {
    const InterfaceConfig& config = state.m_config;
    logger.debug() << "Deleting routes for" << config.m_hopType;
    for (const IPAddress& ip : config.m_allowedIPAddressRanges) {
      wgutils()->deleteRoutePrefix(ip);
    }
    wgutils()->deletePeer(config);
  }

  // Cleanup routing for excluded addresses.
  for (auto iterator = m_excludedAddrSet.constBegin();
       iterator != m_excludedAddrSet.constEnd(); ++iterator) {
    wgutils()->deleteExclusionRoute(iterator.key());
  }
  m_excludedAddrSet.clear();

  m_connections.clear();
  const bool deleted = wgutils()->deleteInterface();
  if (emitSignals) {
    emit disconnected();
  }
  return deleted;
}

QString Daemon::logs() {
  return {};
}

void Daemon::cleanLogs() { }

bool Daemon::supportServerSwitching(const InterfaceConfig& config) const {
  if (!m_connections.contains(config.m_hopType)) {
    return false;
  }
  const InterfaceConfig& current =
      m_connections.value(config.m_hopType).m_config;

  return current.m_privateKey == config.m_privateKey &&
         current.m_deviceIpv4Address == config.m_deviceIpv4Address &&
         current.m_deviceIpv6Address == config.m_deviceIpv6Address &&
         current.m_serverIpv4Gateway == config.m_serverIpv4Gateway &&
         current.m_serverIpv6Gateway == config.m_serverIpv6Gateway;
}

bool Daemon::switchServer(const InterfaceConfig& config) {
  Q_ASSERT(wgutils() != nullptr);

  logger.debug() << "Switching server for" << config.m_hopType;

  Q_ASSERT(m_connections.contains(config.m_hopType));
  const InterfaceConfig& lastConfig =
      m_connections.value(config.m_hopType).m_config;

  // Configure routing for new excluded addresses.
  for (const QString& i : config.m_excludedAddresses) {
    const QString address = i.trimmed();
    if (address.isEmpty()) {
      continue;
    }
    addExclusionRoute(IPAddress(address));
  }

  // Activate the new peer and its routes.
  if (!wgutils()->updatePeer(config)) {
    logger.error() << "Server switch failed to update the wireguard interface";
    return false;
  }
  for (const IPAddress& ip : config.m_allowedIPAddressRanges) {
    if (!wgutils()->updateRoutePrefix(ip)) {
      logger.error() << "Server switch failed to update the routing table";
      break;
    }
  }

  // Remove routing entries for the old peer.
  for (const QString& i : lastConfig.m_excludedAddresses) {
    const QString address = i.trimmed();
    if (address.isEmpty()) {
      continue;
    }
    delExclusionRoute(QHostAddress(address));
  }
  for (const IPAddress& ip : lastConfig.m_allowedIPAddressRanges) {
    if (!config.m_allowedIPAddressRanges.contains(ip)) {
      wgutils()->deleteRoutePrefix(ip);
    }
  }

  // Remove the old peer if it is no longer necessary.
  if (config.m_serverPublicKey != lastConfig.m_serverPublicKey) {
    if (!wgutils()->deletePeer(lastConfig)) {
      return false;
    }
  }

  m_connections[config.m_hopType] = ConnectionState(config);
  return true;
}

QJsonObject Daemon::getStatus() {
  Q_ASSERT(wgutils() != nullptr);
  QJsonObject json;
  logger.debug() << "Status request";

  if (!wgutils()->interfaceExists() || m_connections.isEmpty()) {
    json.insert("connected", QJsonValue(false));
    return json;
  }

  const ConnectionState& connection = m_connections.first();
  QList<WireguardUtils::PeerStatus> peers = wgutils()->getPeerStatus();
  for (const WireguardUtils::PeerStatus& status : peers) {
    if (!peerKeysMatch(status.m_pubkey, connection.m_config.m_serverPublicKey)) {
      continue;
    }
    json.insert("connected", QJsonValue(true));
    json.insert("serverIpv4Gateway",
                QJsonValue(connection.m_config.m_serverIpv4Gateway));
    json.insert("deviceIpv4Address",
                QJsonValue(connection.m_config.m_deviceIpv4Address));
    json.insert("date", connection.m_date.toString());
    json.insert("txBytes", QJsonValue(status.m_txBytes));
    json.insert("rxBytes", QJsonValue(status.m_rxBytes));
    return json;
  }

  json.insert("connected", QJsonValue(false));
  return json;
}

void Daemon::checkHandshake() {
  Q_ASSERT(wgutils() != nullptr);

  logger.debug() << "Checking for handshake...";

  int pendingHandshakes = 0;
  QList<WireguardUtils::PeerStatus> peers = wgutils()->getPeerStatus();
  for (ConnectionState& connection : m_connections) {
    const InterfaceConfig& config = connection.m_config;
    if (connection.m_date.isValid()) {
      continue;
    }
    // Check if the handshake has completed.
    for (const WireguardUtils::PeerStatus& status : peers) {
      if (!peerKeysMatch(config.m_serverPublicKey, status.m_pubkey)) {
        continue;
      }
      if (status.m_handshake != 0) {
        connection.m_date.setMSecsSinceEpoch(status.m_handshake);
        logger.info() << "VPN handshake tunnel=" << wgutils()->interfaceName()
                      << "rx_bytes=" << QString::number(status.m_rxBytes)
                      << "tx_bytes=" << QString::number(status.m_txBytes);
        emit connected(status.m_pubkey);
        configureSplitTunnelDnsRoutes(config);
        refreshSplitTunnelStaticRoutes(config.m_excludedAddresses);
        refreshSplitTunnelDnsRoutes(m_splitTunnelDnsResolveHosts);
      }
    }

    if (!connection.m_date.isValid()) {
      pendingHandshakes++;
    }
  }

  // Check again if there were connections that haven't completed a handshake.
  if (pendingHandshakes > 0) {
    m_handshakeTimer.start(HANDSHAKE_POLL_MSEC);
  }
}

void Daemon::configureSplitTunnelDnsRoutes(const InterfaceConfig& config) {
  if (!dnsutils()) {
    return;
  }

  ++m_splitTunnelDnsGeneration;
  m_splitTunnelDnsKillSwitchEnabled = config.m_killSwitchEnabled;
  resetSplitTunnelDnsRetry();
  clearSplitTunnelDnsRoutes();

  m_splitTunnelDnsResolveHosts.clear();
  QStringList dnsRules;
  for (const QString& ruleText : config.m_splitTunnelDnsRules) {
    const amnezia::SplitTunnelRule rule =
        amnezia::SplitTunnelRule::fromText(ruleText);
    if (!rule.isValid() ||
        rule.type() == amnezia::SplitTunnelRule::Type::IpSubnet) {
      continue;
    }
    if (rule.type() == amnezia::SplitTunnelRule::Type::ExactHost) {
      m_splitTunnelDnsResolveHosts.append(rule.normalizedText());
    }
    dnsRules.append(rule.normalizedText());
  }
  m_splitTunnelDnsResolveHosts.removeDuplicates();
  dnsRules.removeDuplicates();
  dnsutils()->configureSplitTunnelRules(dnsRules);
}

void Daemon::clearSplitTunnelDnsRoutes() {
  for (const IPAddress& route : m_splitTunnelDnsRoutes) {
    if (m_excludedAddrSet.contains(route) && !delExclusionRoute(route)) {
      logger.warning() << "Failed to delete split-tunnel DNS route"
                       << route.toString();
    }
  }
  m_splitTunnelDnsRoutes.clear();
}

void Daemon::refreshSplitTunnelStaticRoutes(const QStringList& addresses) {
  for (const QString& i : addresses) {
    const QString address = i.trimmed();
    if (address.isEmpty()) {
      continue;
    }
    addExclusionRoute(IPAddress(address));
  }
}

void Daemon::refreshSplitTunnelDnsRoutes(const QStringList& hosts) {
  const int generation = m_splitTunnelDnsGeneration;
  for (const QString& host : hosts) {
    QHostInfo::lookupHost(host, this, [this, host, generation](const QHostInfo& info) {
      if (generation != m_splitTunnelDnsGeneration) {
        return;
      }
      QStringList ips;
      for (const QHostAddress& address : info.addresses()) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol) {
          ips.append(address.toString());
        }
      }
      ips.removeDuplicates();
      if (!ips.isEmpty()) {
        m_splitTunnelDnsRetryAttempts.remove(host);
        m_splitTunnelDnsRetryDueAt.remove(host);
        onSplitTunnelHostResolved(host, ips);
      } else {
        const int attempt = m_splitTunnelDnsRetryAttempts.value(host, 0);
        m_splitTunnelDnsRetryAttempts.insert(host, attempt + 1);
        m_splitTunnelDnsRetryDueAt.insert(
            host, QDateTime::currentMSecsSinceEpoch() +
                      amnezia::SplitTunnelRoutePlanner::dnsRetryDelayMs(attempt));
        logger.warning() << "Split-tunnel DNS refresh failed for" << host
                         << info.errorString();
        scheduleSplitTunnelDnsRetry();
      }
    });
  }
}

void Daemon::scheduleSplitTunnelDnsRetry()
{
  if (m_splitTunnelDnsRetryDueAt.isEmpty()) {
    m_splitTunnelDnsRetryTimer.stop();
    return;
  }
  qint64 earliest = 0;
  for (auto it = m_splitTunnelDnsRetryDueAt.constBegin();
       it != m_splitTunnelDnsRetryDueAt.constEnd(); ++it) {
    if (earliest == 0 || it.value() < earliest) {
      earliest = it.value();
    }
  }
  const qint64 delay =
      qMax<qint64>(0, earliest - QDateTime::currentMSecsSinceEpoch());
  const int delayMs = static_cast<int>(qMin<qint64>(delay, 600000));
  m_splitTunnelDnsRetryTimer.stop();
  m_splitTunnelDnsRetryTimer.start(delayMs);
  logger.info() << "Split-tunnel DNS retry scheduled in" << delayMs
                << "ms pending=" << m_splitTunnelDnsRetryDueAt.size();
}

void Daemon::resetSplitTunnelDnsRetry()
{
  m_splitTunnelDnsRetryTimer.stop();
  m_splitTunnelDnsRetryAttempts.clear();
  m_splitTunnelDnsRetryDueAt.clear();
}

void Daemon::onSplitTunnelHostResolved(const QString& host,
                                       const QStringList& ips) {
  logger.debug() << "Split tunnel DNS resolved" << host << ips;

  QStringList routedIps;
  for (const QString& ip : ips) {
    const IPAddress route(ip);
    if (m_splitTunnelDnsRoutes.contains(route)) {
      continue;
    }
    if (addExclusionRoute(route)) {
      m_splitTunnelDnsRoutes.insert(route);
      routedIps.append(ip);
    } else {
      logger.warning() << "Failed to add split-tunnel exclusion route"
                       << host << ip;
    }
  }

  if (m_splitTunnelDnsKillSwitchEnabled && !routedIps.isEmpty()) {
    KillSwitch::instance()->addAllowedRange(routedIps);
  }
}
