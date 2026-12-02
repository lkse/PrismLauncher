// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QHash>
#include <QString>

namespace PackFileState {

/// Relative path (with '/' separators) -> hex sha512 of the pack's original file.
using FileHashes = QHash<QString, QString>;

constexpr auto SNAPSHOT_FILE = "pack-base.json";

QString snapshotPath(const QString& mrpackDir);

FileHashes read(const QString& mrpackDir);
void write(const QString& mrpackDir, const QString& versionId, const FileHashes& hashes);

void merge(FileHashes& target, const FileHashes& source);

QString hashFile(const QString& absolutePath);

/// Hash every file under a pack folder, keyed by its path relative to root.
FileHashes hashFolder(const QString& root);

}  // namespace PackFileState
