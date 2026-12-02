// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *  Copyright (C) 2023 TheKodeToad <TheKodeToad@proton.me>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, version 3.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "ModrinthPackExportTask.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QMessageBox>
#include <QtConcurrentRun>
#include <algorithm>
#include <utility>
#include "Json.h"
#include "MMCZip.h"
#include "archive/ExportToZipTask.h"
#include "minecraft/PackProfile.h"
#include "minecraft/mod/ModFolderModel.h"
#include "modplatform/ModIndex.h"
#include "modplatform/helpers/HashUtils.h"
#include "modplatform/helpers/PackIdentity.h"
#include "tasks/Task.h"

const QStringList ModrinthPackExportTask::PREFIXES({ "mods/", "coremods/", "resourcepacks/", "texturepacks/", "shaderpacks/" });
const QStringList ModrinthPackExportTask::FILE_EXTENSIONS({ "jar", "litemod", "zip" });

ModrinthPackExportTask::ModrinthPackExportTask(const QString& version,
                                               const QString& summary,
                                               bool optionalFiles,
                                               MinecraftInstance* instance,
                                               QList<ExportJob> jobs,
                                               MMCZip::FilterFileFunction filter)
    : version(version)
    , summary(summary)
    , optionalFiles(optionalFiles)
    , instance(instance)
    , gameRoot(instance->gameRoot())
    , jobs(std::move(jobs))
    , filter(std::move(filter))
{}

void ModrinthPackExportTask::executeTask()
{
    setStatus(tr("Searching for files..."));
    setProgress(0, 0);
    collectFiles();
}

bool ModrinthPackExportTask::abort()
{
    if (task) {
        task->abort();
        return true;
    }
    return false;
}

void ModrinthPackExportTask::collectFiles()
{
    setAbortable(false);
    QCoreApplication::processEvents();

    files.clear();
    if (!MMCZip::collectFileListRecursively(instance->gameRoot(), nullptr, &files, filter)) {
        emitFailed(tr("Could not search for files"));
        return;
    }

    pendingHashes.clear();
    resolvedFiles.clear();

    instance->loaderModList()->update();
    connect(instance->loaderModList(), &ModFolderModel::updateFinished, this, &ModrinthPackExportTask::collectHashes);
}

void ModrinthPackExportTask::collectHashes()
{
    setStatus(tr("Finding file hashes..."));
    for (const QFileInfo& file : files) {
        QCoreApplication::processEvents();

        const QString relative = gameRoot.relativeFilePath(file.absoluteFilePath());
        // require sensible file types
        if (!std::ranges::any_of(PREFIXES, [&relative](const QString& prefix) { return relative.startsWith(prefix); })) {
            continue;
        }
        if (!std::ranges::any_of(FILE_EXTENSIONS, [&relative](const QString& extension) {
                return relative.endsWith('.' + extension) || relative.endsWith('.' + extension + ".disabled");
            })) {
            continue;
        }

        QFile openFile(file.absoluteFilePath());
        if (!openFile.open(QFile::ReadOnly)) {
            qWarning() << "Could not open" << file << "for hashing:" << openFile.errorString();
            continue;
        }

        const QByteArray data = openFile.readAll();
        if (openFile.error() != QFileDevice::NoError) {
            qWarning() << "Could not read" << file << "error:" << openFile.errorString();
            continue;
        }
        auto sha512 = Hashing::hash(data, Hashing::Algorithm::Sha512);

        auto allMods = instance->loaderModList()->allMods();
        const Mod* mod = nullptr;
        if (auto modIter = std::find_if(allMods.begin(), allMods.end(), [&file](Mod* mod) { return mod->fileinfo() == file; });
            modIter != allMods.end()) {
            mod = *modIter;
        }

        // skip mods whose side conflicts with every export job
        // (a file matching any job is hashed/resolved once, shared by all jobs)
        if (mod != nullptr) {
            const auto modSide = mod->metadata() != nullptr ? mod->metadata()->side : mod->details().side;
            const bool matchesAnyJob = std::any_of(jobs.cbegin(), jobs.cend(), [modSide](const ExportJob& job) {
                if (job.targetSide == ModPlatform::SideType::UniversalSide || modSide == ModPlatform::SideType::UniversalSide ||
                    modSide == ModPlatform::SideType::NoSide)
                    return true;
                if (job.targetSide == ModPlatform::SideType::ServerSide)
                    return modSide != ModPlatform::SideType::ClientSide;
                if (job.targetSide == ModPlatform::SideType::ClientSide)
                    return modSide != ModPlatform::SideType::ServerSide;
                return true;
            });
            if (!matchesAnyJob) {
                qDebug() << "Skipping" << relative << "for side export (" << modSide.toString() << ")";
                sideExcludedFiles.append(relative);
                continue;
            }
        }

        if (mod != nullptr) {
            if (mod->metadata() != nullptr) {
                const QUrl& url = mod->metadata()->url;
                // ensure the url is permitted on modrinth.com
                if (!url.isEmpty() && BuildConfig.MODRINTH_MRPACK_HOSTS.contains(url.host())) {
                    qDebug() << "Resolving" << relative << "from index";

                    auto sha1 = Hashing::hash(data, Hashing::Algorithm::Sha1);

                    ResolvedFile resolvedFile{ sha1, sha512, url.toEncoded(), openFile.size(), mod->metadata()->side };
                    resolvedFiles[relative] = resolvedFile;

                    // nice! we've managed to resolve based on local metadata!
                    // no need to enqueue it
                    continue;
                }
            }
        }

        qDebug() << "Enqueueing" << relative << "for Modrinth query";
        pendingHashes[relative] = sha512;
    }

    setAbortable(true);
    makeApiRequest();
}

void ModrinthPackExportTask::makeApiRequest()
{
    if (pendingHashes.isEmpty()) {
        buildZips();
    } else {
        setStatus(tr("Finding versions for hashes..."));
        auto [versionsTask, response] = ModrinthAPI::currentVersions(pendingHashes.values(), "sha512");
        task = versionsTask;
        connect(task.get(), &Task::succeeded, this, [this, response]() { parseApiResponse(response); });
        connect(task.get(), &Task::failed, this, &ModrinthPackExportTask::emitFailed);
        connect(task.get(), &Task::aborted, this, &ModrinthPackExportTask::emitAborted);
        task->start();
    }
}

void ModrinthPackExportTask::parseApiResponse(QByteArray* response)
{
    task = nullptr;

    auto doc = Json::requireDocument(*response);
    if (!doc) {
        emitFailed(tr("Failed to parse versions response: %1").arg(doc.error()));
        return;
    }
    QMapIterator<QString, QString> iterator(pendingHashes);
    while (iterator.hasNext()) {
        iterator.next();

        const QJsonObject obj = doc.value()[iterator.value()].toObject();
        if (obj.isEmpty()) {
            continue;
        }

        const QJsonArray filesArray = obj["files"].toArray();
        if (auto fileIter = std::ranges::find_if(
                filesArray, [&iterator](const QJsonValue& file) { return file["hashes"]["sha512"] == iterator.value(); });
            fileIter != filesArray.end()) {
            // map the file to the url
            resolvedFiles[iterator.key()] = ResolvedFile{ .sha1 = fileIter->toObject()["hashes"].toObject()["sha1"].toString(),
                                                          .sha512 = iterator.value(),
                                                          .url = fileIter->toObject()["url"].toString(),
                                                          .size = fileIter->toObject()["size"].toInt() };
        }
    }
    pendingHashes.clear();
    buildZips();
}

void ModrinthPackExportTask::buildZips()
{
    buildIndex = 0;
    buildNextZip();
}

// Writes one pack per job, sequentially. Hashing and Modrinth lookups already
// happened once (see collectHashes), so only the zip copies are repeated.
void ModrinthPackExportTask::buildNextZip()
{
    if (buildIndex >= jobs.size()) {
        emitSucceeded();
        return;
    }

    const ExportJob& job = jobs.at(buildIndex);

    setStatus(tr("Adding files for %1...").arg(job.name));

    // Keep the id this instance already has; instances that weren't imported get a
    // fresh random one. It is never derived from the files, so identical instances
    // cannot end up with the same id.
    auto packUuid = instance->getPackUuid();
    if (packUuid.isEmpty()) {
        packUuid = PackIdentity::createId();
        instance->setPackUuid(packUuid);
        instance->saveNow();
    }

    auto zipTask = makeShared<MMCZip::ExportToZipTask>(job.output, gameRoot, files, "overrides/", true);
    zipTask->addExtraFile("modrinth.index.json", generateIndex(job));
    zipTask->addExtraFile(PackIdentity::FILE_NAME, PackIdentity::serialize(packUuid));

    QList<QString> excludeFiles = resolvedFiles.keys();
    excludeFiles << sideExcludedFiles;
    // resolved files drawn for the other jobs must not leak into this pack's overrides either
    for (auto iterator = resolvedFiles.constBegin(); iterator != resolvedFiles.constEnd(); ++iterator) {
        if (iterator->side == ModPlatform::SideType::NoSide)
            continue;
        const bool sideConflict = (job.targetSide == ModPlatform::SideType::ServerSide && iterator->side == ModPlatform::SideType::ClientSide) ||
                                  (job.targetSide == ModPlatform::SideType::ClientSide && iterator->side == ModPlatform::SideType::ServerSide);
        if (sideConflict)
            excludeFiles.append(iterator.key());
    }
    zipTask->setExcludeFiles(excludeFiles);

    auto progressStep = std::make_shared<TaskStepProgress>();
    connect(zipTask.get(), &Task::finished, this, [this, progressStep] {
        progressStep->state = TaskStepState::Succeeded;
        stepProgress(*progressStep);
    });

    connect(zipTask.get(), &Task::succeeded, this, [this] {
        ++buildIndex;
        buildNextZip();
    });
    connect(zipTask.get(), &Task::aborted, this, &ModrinthPackExportTask::emitAborted);
    connect(zipTask.get(), &Task::failed, this, [this, progressStep](QString reason) {
        progressStep->state = TaskStepState::Failed;
        stepProgress(*progressStep);
        emitFailed(std::move(reason));
    });
    connect(zipTask.get(), &Task::stepProgress, this, &ModrinthPackExportTask::propagateStepProgress);

    connect(zipTask.get(), &Task::progress, this, [this, progressStep](qint64 current, qint64 total) {
        progressStep->update(current, total);
        stepProgress(*progressStep);
    });
    connect(zipTask.get(), &Task::status, this, [this, progressStep](QString status) {
        progressStep->status = std::move(status);
        stepProgress(*progressStep);
    });
    task.reset(zipTask);
    zipTask->start();
}

QByteArray ModrinthPackExportTask::generateIndex(const ExportJob& job)
{
    QJsonObject out;
    out["formatVersion"] = 1;
    out["game"] = "minecraft";
    out["name"] = job.name;
    out["versionId"] = version;
    if (!summary.isEmpty()) {
        out["summary"] = summary;
    }

    if (instance) {
        auto* profile = instance->getPackProfile();
        // collect all supported components
        const ComponentPtr minecraft = profile->getComponent("net.minecraft");
        const ComponentPtr quilt = profile->getComponent("org.quiltmc.quilt-loader");
        const ComponentPtr fabric = profile->getComponent("net.fabricmc.fabric-loader");
        const ComponentPtr forge = profile->getComponent("net.minecraftforge");
        const ComponentPtr neoForge = profile->getComponent("net.neoforged");

        // convert all available components to mrpack dependencies
        QJsonObject dependencies;
        if (minecraft != nullptr) {
            dependencies["minecraft"] = minecraft->m_version;
        }
        if (quilt != nullptr) {
            dependencies["quilt-loader"] = quilt->m_version;
        }
        if (fabric != nullptr) {
            dependencies["fabric-loader"] = fabric->m_version;
        }
        if (forge != nullptr) {
            dependencies["forge"] = forge->m_version;
        }
        if (neoForge != nullptr) {
            dependencies["neoforge"] = neoForge->m_version;
        }

        out["dependencies"] = dependencies;
    }

    QJsonArray filesOut;
    for (auto iterator = resolvedFiles.constBegin(); iterator != resolvedFiles.constEnd(); iterator++) {
        // files drawn for the other jobs do not belong in this job's index
        if (iterator->side != ModPlatform::SideType::NoSide) {
            const bool sideConflict = (job.targetSide == ModPlatform::SideType::ServerSide && iterator->side == ModPlatform::SideType::ClientSide) ||
                                      (job.targetSide == ModPlatform::SideType::ClientSide && iterator->side == ModPlatform::SideType::ServerSide);
            if (sideConflict)
                continue;
        }

        QJsonObject fileOut;

        QString path = iterator.key();
        const ResolvedFile& value = iterator.value();

        QJsonObject env;

        // detect disabled mod
        const QFileInfo pathInfo(path);
        const bool isDisabled = optionalFiles && pathInfo.suffix() == "disabled";
        if (isDisabled) {
            // rename it
            path = pathInfo.dir().filePath(pathInfo.completeBaseName());
        }

        if (job.targetSide == ModPlatform::SideType::ServerSide) {
            // server pack: everything in it is for the server only
            env["client"] = "unsupported";
            env["server"] = isDisabled ? "optional" : "required";
        } else if (job.targetSide == ModPlatform::SideType::ClientSide) {
            // client pack: everything in it is for the client only
            env["client"] = isDisabled ? "optional" : "required";
            env["server"] = "unsupported";
        } else {
            env["client"] = isDisabled ? "optional" : "required";
            env["server"] = isDisabled ? "optional" : "required";

            // a server side mod does not imply that the mod does not work on the client
            // however, if a mrpack mod is marked as server-only it will not install on the client
            if (iterator->side == ModPlatform::SideType::ClientSide) {
                env["server"] = "unsupported";
            }
        }

        fileOut["env"] = env;

        fileOut["path"] = path;
        fileOut["downloads"] = QJsonArray{ iterator->url };

        QJsonObject hashes;
        hashes["sha1"] = value.sha1;
        hashes["sha512"] = value.sha512;
        fileOut["hashes"] = hashes;

        fileOut["fileSize"] = value.size;
        filesOut << fileOut;
    }
    out["files"] = filesOut;

    return QJsonDocument(out).toJson(QJsonDocument::Compact);
}
