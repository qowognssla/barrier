/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License.
 */

#include "NetworkAddressUtil.h"

#include <QFile>
#include <QHostAddress>
#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QTextStream>
#include <QtGlobal>

#include <algorithm>
#include <limits>

namespace {

int interfacePriority(const QNetworkInterface& interface)
{
    int priority = 200;
#if QT_VERSION >= QT_VERSION_CHECK(5, 11, 0)
    switch (interface.type()) {
    case QNetworkInterface::Ethernet:
        priority = 400;
        break;
    case QNetworkInterface::Wifi:
        priority = 300;
        break;
    case QNetworkInterface::Virtual:
        priority = 100;
        break;
    default:
        break;
    }
#endif
    if (interface.flags().testFlag(QNetworkInterface::CanBroadcast)) {
        priority += 20;
    }
    if (interface.flags().testFlag(QNetworkInterface::IsPointToPoint)) {
        priority -= 100;
    }
    return priority;
}

bool preferredBefore(const LocalIPv4Address& left,
                     const LocalIPv4Address& right,
                     const QString& preferredInterface)
{
    const bool leftPreferred = left.interfaceName == preferredInterface;
    const bool rightPreferred = right.interfaceName == preferredInterface;
    if (leftPreferred != rightPreferred) {
        return leftPreferred;
    }
    if (left.interfacePriority != right.interfacePriority) {
        return left.interfacePriority > right.interfacePriority;
    }
    if (left.interfaceIndex != right.interfaceIndex) {
        return left.interfaceIndex < right.interfaceIndex;
    }
    return left.address < right.address;
}

} // namespace

QList<LocalIPv4Address>
activeLocalIPv4Addresses()
{
    QList<LocalIPv4Address> result;
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& interface : interfaces) {
        const auto flags = interface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) ||
            !flags.testFlag(QNetworkInterface::IsRunning) ||
            flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : interface.addressEntries()) {
            if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol ||
                entry.ip().isLoopback()) {
                continue;
            }
            LocalIPv4Address candidate;
            candidate.address = entry.ip().toString();
            candidate.interfaceName = interface.name();
            candidate.prefixLength = entry.prefixLength();
            candidate.interfaceIndex = interface.index();
            candidate.interfacePriority = interfacePriority(interface);
            result.append(candidate);
        }
    }
    return result;
}

QString
defaultRouteInterfaceName()
{
#if defined(Q_OS_LINUX)
    QFile routes("/proc/net/route");
    if (!routes.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    QTextStream stream(&routes);
    stream.readLine(); // header
    QString selected;
    unsigned long bestMetric = std::numeric_limits<unsigned long>::max();
    while (!stream.atEnd()) {
        const QStringList fields = stream.readLine().simplified().split(' ');
        if (fields.size() < 8 || fields[1] != QLatin1String("00000000")) {
            continue;
        }
        bool flagsOk = false;
        bool metricOk = false;
        const unsigned long flags = fields[3].toULong(&flagsOk, 16);
        const unsigned long metric = fields[6].toULong(&metricOk, 10);
        if (flagsOk && metricOk && (flags & 0x1u) != 0 && metric < bestMetric) {
            selected = fields[0];
            bestMetric = metric;
        }
    }
    return selected;
#else
    return {};
#endif
}

bool
hasOverlappingIPv4Subnets(const QList<LocalIPv4Address>& addresses)
{
    for (int i = 0; i < addresses.size(); ++i) {
        const QHostAddress first(addresses[i].address);
        for (int j = i + 1; j < addresses.size(); ++j) {
            if (addresses[i].interfaceName == addresses[j].interfaceName) {
                continue;
            }
            const QHostAddress second(addresses[j].address);
            if (first.isInSubnet(second, addresses[j].prefixLength) ||
                second.isInSubnet(first, addresses[i].prefixLength)) {
                return true;
            }
        }
    }
    return false;
}

QString
preferredLocalIPv4Address(const QList<LocalIPv4Address>& addresses,
                          const QString& preferredInterface)
{
    if (addresses.isEmpty()) {
        return {};
    }
    QList<LocalIPv4Address> sorted = addresses;
    std::sort(sorted.begin(), sorted.end(),
              [&preferredInterface](const LocalIPv4Address& left,
                                    const LocalIPv4Address& right) {
                  return preferredBefore(left, right, preferredInterface);
              });
    return sorted.first().address;
}

QString
recommendedServerBindAddress(const QList<LocalIPv4Address>& addresses,
                             const QString& preferredInterface)
{
    if (!hasOverlappingIPv4Subnets(addresses)) {
        return {};
    }
    return preferredLocalIPv4Address(addresses, preferredInterface);
}

QString
recommendedServerBindAddress()
{
    // Do not follow a flapping default route when two interfaces cover the
    // same subnet. Prefer the stable interface ranking (wired before Wi-Fi);
    // users can still override this through Settings > Network interface.
    return recommendedServerBindAddress(activeLocalIPv4Addresses());
}

QString
localNetworkFingerprint(const QList<LocalIPv4Address>& addresses)
{
    QStringList values;
    for (const LocalIPv4Address& address : addresses) {
        values.append(QStringLiteral("%1|%2|%3/%4")
                          .arg(address.interfaceIndex)
                          .arg(address.interfaceName)
                          .arg(address.address)
                          .arg(address.prefixLength));
    }
    values.sort();
    return values.join(';');
}

QString
localNetworkFingerprint()
{
    return localNetworkFingerprint(activeLocalIPv4Addresses());
}
