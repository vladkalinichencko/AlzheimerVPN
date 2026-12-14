/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DAEMON_H
#define DAEMON_H

#include <QDateTime>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QTimer>

#include "daemon/daemonerrors.h"
#include "daemonerrors.h"
#include "dnsutils.h"
#include "interfaceconfig.h"
#include "iputils.h"
#include "wireguardutils.h"

class Daemon : public QObject {
  Q_OBJECT

 public:
  enum Op {
    Up,
    Down,
    Switch,
  };

  explicit Daemon(QObject* parent);
  ~Daemon();

  static Daemon* instance();

  static bool parseConfig(const QJsonObject& obj, InterfaceConfig& config);

  virtual bool activate(const InterfaceConfig& config);
  virtual bool deactivate(bool emitSignals = true);
  virtual QJsonObject getStatus();

  // Callback before any Activating measure is done
  virtual void prepareActivation(const InterfaceConfig& config, int inetAdapterIndex = 0) {
      Q_UNUSED(config)  };
  virtual void activateSplitTunnel(const InterfaceConfig& config, int vpnAdapterIndex = 0) {
      Q_UNUSED(config)  };

  QString logs();
  void cleanLogs();

 signals:
  void connected(const QString& pubkey);
  /**
   * Can be fired if a call to activate() was unsucessfull
   * and connected systems should rollback
   */
  void activationFailure();
  void disconnected();
  void backendFailure(DaemonError reason = DaemonError::ERROR_FATAL);

 private:
  bool maybeUpdateResolvers(const InterfaceConfig& config);
  bool addExclusionRoute(const IPAddress& address);
  bool delExclusionRoute(const IPAddress& address);

  // Daemon-side split-tunnel DNS pipeline: resolve host rules to exclusion routes
  // after activation and keep them fresh from observed DNS answers.
  void configureSplitTunnelDnsRoutes(const InterfaceConfig& config);
  void refreshSplitTunnelStaticRoutes(const QStringList& addresses);
  void clearSplitTunnelDnsRoutes();
  void refreshSplitTunnelDnsRoutes(const QStringList& hosts);
  void scheduleSplitTunnelDnsRetry();
  void resetSplitTunnelDnsRetry();
 protected:
  virtual bool run(Op op, const InterfaceConfig& config) {
    Q_UNUSED(op);
    Q_UNUSED(config);
    return true;
  }
  virtual bool supportServerSwitching(const InterfaceConfig& config) const;
  virtual bool switchServer(const InterfaceConfig& config);
  virtual WireguardUtils* wgutils() const = 0;
  virtual bool supportIPUtils() const { return false; }
  virtual IPUtils* iputils() { return nullptr; }
  virtual DnsUtils* dnsutils() { return nullptr; }
  void onSplitTunnelHostResolved(const QString& host, const QStringList& ips);

  static bool parseStringList(const QJsonObject& obj, const QString& name,
                              QStringList& list);

  void checkHandshake();

  class ConnectionState {
   public:
    ConnectionState(){};
    ConnectionState(const InterfaceConfig& config) { m_config = config; }
    QDateTime m_date;
    InterfaceConfig m_config;
  };
  QMap<InterfaceConfig::HopType, ConnectionState> m_connections;
  QHash<IPAddress, int> m_excludedAddrSet;
  QTimer m_handshakeTimer;

  // Exact hosts we resolve once after activation without blocking the tunnel start.
  QStringList m_splitTunnelDnsResolveHosts;
  // IPs we already added exclusion routes for via this mechanism, so we can
  // tear them down on disconnect or rule change without touching the rest.
  QSet<IPAddress> m_splitTunnelDnsRoutes;
  // Generation counter — incremented on every rule reconfigure or shutdown,
  // so in-flight async resolves can detect they are obsolete and stop.
  int m_splitTunnelDnsGeneration = 0;
  bool m_splitTunnelDnsKillSwitchEnabled = false;
  QTimer m_splitTunnelDnsRetryTimer;
  QHash<QString, int> m_splitTunnelDnsRetryAttempts;
  QHash<QString, qint64> m_splitTunnelDnsRetryDueAt;
};

#endif  // DAEMON_H
