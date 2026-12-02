// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QString>

namespace PackIdentity {

/// Sidecar stored at the root of an exported mrpack. Launchers that don't know
/// about it simply ignore the file, so this is safe to add to any pack.
constexpr auto FILE_NAME = "prism-pack.json";

/// Read the stable id from an extracted pack. Empty when the pack has none.
QString readId(const QString& packRoot);

/// Generate a fresh, random id. Never derived from pack contents: two instances
/// built from identical files must still end up with different ids.
QString createId();

/// Serialize an id for the sidecar file.
QByteArray serialize(const QString& id);

}  // namespace PackIdentity
