/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License.
 */

#include "NetworkAddressUtil.h"

#include <gtest/gtest.h>

namespace {

LocalIPv4Address address(const char* ip, const char* interfaceName,
                         int prefix, int index, int priority)
{
    LocalIPv4Address value;
    value.address = QString::fromLatin1(ip);
    value.interfaceName = QString::fromLatin1(interfaceName);
    value.prefixLength = prefix;
    value.interfaceIndex = index;
    value.interfacePriority = priority;
    return value;
}

} // namespace

TEST(NetworkAddressUtilTests, overlappingSubnet_prefersDefaultRouteInterface)
{
    const QList<LocalIPv4Address> addresses = {
        address("192.168.137.103", "usb0", 24, 3, 420),
        address("192.168.137.4", "wifi0", 24, 4, 320),
    };

    EXPECT_TRUE(hasOverlappingIPv4Subnets(addresses));
    EXPECT_EQ(QString("192.168.137.4"),
              recommendedServerBindAddress(addresses, "wifi0"));
}

TEST(NetworkAddressUtilTests, overlappingSubnet_withoutRoute_prefersWiredPriority)
{
    const QList<LocalIPv4Address> addresses = {
        address("192.168.137.4", "wifi0", 24, 4, 320),
        address("192.168.137.103", "usb0", 24, 3, 420),
    };

    EXPECT_EQ(QString("192.168.137.103"),
              recommendedServerBindAddress(addresses));
}

TEST(NetworkAddressUtilTests, separateSubnets_preservesWildcardBinding)
{
    const QList<LocalIPv4Address> addresses = {
        address("192.168.10.20", "ethernet0", 24, 3, 420),
        address("10.0.0.20", "wifi0", 24, 4, 320),
    };

    EXPECT_FALSE(hasOverlappingIPv4Subnets(addresses));
    EXPECT_TRUE(recommendedServerBindAddress(addresses).isEmpty());
}

TEST(NetworkAddressUtilTests, fingerprint_isIndependentOfEnumerationOrder)
{
    const LocalIPv4Address wired = address("192.168.137.103", "usb0", 24, 3, 420);
    const LocalIPv4Address wifi = address("192.168.137.4", "wifi0", 24, 4, 320);

    EXPECT_EQ(localNetworkFingerprint({wired, wifi}),
              localNetworkFingerprint({wifi, wired}));
}
