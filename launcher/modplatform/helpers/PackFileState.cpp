// SPDX-License-Identifier: GPL-3.0-only

#include "PackFileState.h"

#include <QDir>
#include <QDirListing>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

#include "FileSystem.h"
#include "modplatform/helpers/HashUtils.h"

namespace PackFileState {

QString snapshotPath(const QString& mrpackDir)
{
    return FS::PathCombine(mrpackDir, SNAPSHOT_FILE);
}

FileHashes read(const QString& mrpackDir)
{
    FileHashes result;
    QFile file(snapshotPath(mrpackDir));
    if (!file.open(QIODevice::ReadOnly)) {
        return result;
    }

    const auto doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return result;
    }

    const auto files = doc.object().value("files").toObject();
    for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
        result.insert(it.key(), it.value().toString());
    }
    return result;
}

void write(const QString& mrpackDir, const QString& versionId, const FileHashes& hashes)
{
    QJsonObject files;
    for (auto it = hashes.constBegin(); it != hashes.constEnd(); ++it) {
        files.insert(it.key(), it.value());
    }

    QJsonObject root;
    root["schema"] = 1;
    root["versionId"] = versionId;
    root["files"] = files;

    QFile file(snapshotPath(mrpackDir));
    FS::ensureFilePathExists(file.fileName());
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning() << "Could not write pack baseline" << file.fileName();
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void merge(FileHashes& target, const FileHashes& source)
{
    for (auto it = source.constBegin(); it != source.constEnd(); ++it) {
        target.insert(it.key(), it.value());
    }
}

QString hashFile(const QString& absolutePath)
{
    return Hashing::hash(absolutePath, Hashing::Algorithm::Sha512);
}

FileHashes hashFolder(const QString& root)
{
    FileHashes result;
    if (!QDir(root).exists()) {
        return result;
    }

    QDir dir(root);
    for (const auto& entry : QDirListing(root, QDirListing::IteratorFlag::FilesOnly | QDirListing::IteratorFlag::Recursive)) {
        const auto relative = dir.relativeFilePath(entry.absoluteFilePath()).replace('\\', '/');
        result.insert(relative, hashFile(entry.absoluteFilePath()));
    }
    return result;
}

}  // namespace PackFileState
