// SPDX-License-Identifier: GPL-3.0-only

#include "PackIdentity.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>

#include "FileSystem.h"

namespace PackIdentity {

QString readId(const QString& packRoot)
{
    QFile file(FS::PathCombine(packRoot, FILE_NAME));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }

    const auto doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return {};
    }

    return doc.object().value("id").toString();
}

QString createId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QByteArray serialize(const QString& id)
{
    QJsonObject obj;
    obj["schema"] = 1;
    obj["id"] = id;
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

}  // namespace PackIdentity
