/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License.
 */

#pragma once

#include <QList>
#include <QString>

struct LocalIPv4Address
{
    QString address;
    QString interfaceName;
    int prefixLength = 0;
    int interfaceIndex = 0;
    int interfacePriority = 0;
};

QList<LocalIPv4Address> activeLocalIPv4Addresses();
QString defaultRouteInterfaceName();
bool hasOverlappingIPv4Subnets(const QList<LocalIPv4Address>& addresses);
QString preferredLocalIPv4Address(const QList<LocalIPv4Address>& addresses,
                                  const QString& preferredInterface = QString());

// Return an address only when wildcard listening is ambiguous because two
// active interfaces cover the same IPv4 subnet. Otherwise an empty string
// preserves Barrier's normal listen-on-all-interfaces behaviour.
QString recommendedServerBindAddress(const QList<LocalIPv4Address>& addresses,
                                     const QString& preferredInterface = QString());
QString recommendedServerBindAddress();
QString localNetworkFingerprint(const QList<LocalIPv4Address>& addresses);
QString localNetworkFingerprint();
