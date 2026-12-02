#include "ModrinthInstanceCreationTask.h"

#include "Application.h"
#include "FileSystem.h"
#include "InstanceList.h"
#include "Json.h"

#include "QObjectPtr.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"

#include "minecraft/mod/Mod.h"
#include "modplatform/EnsureMetadataTask.h"
#include "modplatform/helpers/OverrideUtils.h"
#include "modplatform/helpers/PackIdentity.h"
#include "modplatform/helpers/PackFileState.h"
#include "modplatform/packwiz/Packwiz.h"

#include "net/ChecksumValidator.h"

#include "net/ApiRequest.h"
#include "net/NetJob.h"

#include "modplatform/ModIndex.h"
#include "settings/INISettingsObject.h"

#include "ui/dialogs/CustomMessageBox.h"
#include "ui/dialogs/UntrustedModsDialog.h"
#include "ui/pages/modplatform/OptionalModDialog.h"

#include <QAbstractButton>
#include <QDateTime>
#include <QDirListing>
#include <QFileInfo>
#include <QHash>
#include <vector>

bool ModrinthCreationTask::abort()
{
    if (!canAbort()) {
        return false;
    }

    if (m_task) {
        m_task->abort();
    }
    return InstanceTask::abort();
}

void ModrinthCreationTask::executeTask()
{
    auto* instanceList = APPLICATION->instances();

    // An id carried by the pack is authoritative. Packs without one borrow the id
    // of the instance they update, and brand new packs get a fresh random id.
    const auto incomingUuid = PackIdentity::readId(m_stagingPath);
    m_packUuid = incomingUuid;

    // FIXME: How to handle situations when there's more than one install already for a given modpack?
    BaseInstance* inst = nullptr;
    bool matchedByPackId = false;
    if (auto originalId = originalInstanceID(); !originalId.isEmpty()) {
        inst = instanceList->getInstanceById(originalId);
        Q_ASSERT(inst);
    } else if (!incomingUuid.isEmpty()) {
        const auto matches = instanceList->getInstancesByPackUuid(incomingUuid);
        if (matches.size() == 1) {
            inst = matches.first();
            matchedByPackId = true;
        } else if (matches.size() > 1) {
            // UUID4 collisions are vanishingly rare, but never silently pick one.
            auto* dialog = CustomMessageBox::selectable(
                m_parent, tr("Which instance is this pack?"),
                tr("More than one instance has this modpack ID. Which one should be updated?"), QMessageBox::Question,
                QMessageBox::Cancel);
            QHash<QAbstractButton*, BaseInstance*> choices;
            for (auto* candidate : matches) {
                choices.insert(dialog->addButton(candidate->name(), QMessageBox::AcceptRole), candidate);
            }
            auto* cancelButton = dialog->button(QMessageBox::Cancel);
            dialog->exec();
            auto* clicked = dialog->clickedButton();
            if (clicked == cancelButton || !choices.contains(clicked)) {
                emitAborted();
                return;
            }
            inst = choices.value(clicked);
            matchedByPackId = true;
        }
    }

    if (!inst) {
        inst = instanceList->getInstanceByManagedName(originalName());

        if (!inst) {
            inst = instanceList->getInstanceById(originalName());
        }
    }

    if (incomingUuid.isEmpty() && inst) {
        m_packUuid = inst->getPackUuid();
    }
    if (m_packUuid.isEmpty()) {
        m_packUuid = PackIdentity::createId();
    }

    if (inst && !inst->getPackUuid().isEmpty() && !incomingUuid.isEmpty() && inst->getPackUuid() != incomingUuid) {
        auto response = CustomMessageBox::selectable(
                            m_parent, tr("Different modpack ID"),
                            tr("This pack has a different modpack ID than the instance being updated. Updating may break the instance. "
                               "Continue anyway?"),
                            QMessageBox::Warning, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                            ->exec();
        if (response != QMessageBox::Yes) {
            emitAborted();
            return;
        }
    }

    if (!inst) {
        createInstance();
        return;
    }

    QString indexPath = FS::PathCombine(m_stagingPath, "modrinth.index.json");
    if (!parseManifest(indexPath, m_files, true, false)) {
        return;
    }

    auto versionName = inst->getManagedPackVersionName();
    m_rootPath = QFileInfo(inst->gameRoot()).fileName();
    auto versionStr = !versionName.isEmpty() ? tr(" (version %1)").arg(versionName) : "";

    if (shouldConfirmUpdate()) {
        auto shouldUpdate = askIfShouldUpdate(m_parent, versionStr, matchedByPackId);
        if (shouldUpdate == ShouldUpdate::SkipUpdating) {
            createInstance();
            return;
        }
        if (shouldUpdate == ShouldUpdate::Cancel) {
            emitAborted();
            return;
        }
    }

    // Remove repeated files, we don't need to download them!
    QDir oldInstDir(inst->instanceRoot());

    QString oldIndexFolder(FS::PathCombine(oldInstDir.absolutePath(), "mrpack"));

    QString oldIndexPath(FS::PathCombine(oldIndexFolder, "modrinth.index.json"));
    QFileInfo oldIndexFile(oldIndexPath);
    if (oldIndexFile.exists()) {
        std::vector<File> oldFilesAll;
        parseManifest(oldIndexPath, oldFilesAll, false, false);
        auto oldFiles = oldFilesAll;

        planPreservation(inst, oldIndexFolder, oldFilesAll);
        warnAboutIncompatibleUserMods(inst);

        if (!m_conflictingPaths.isEmpty()) {
            auto* dialog = CustomMessageBox::selectable(
                m_parent, tr("Pack files were changed on both sides"),
                tr("You edited files that the new pack version also changes:\n\n%1\n\nKeep your versions, or use the pack's versions?")
                    .arg(m_conflictingPaths.join('\n')),
                QMessageBox::Warning, QMessageBox::Cancel);
            auto* keepMine = dialog->addButton(tr("Keep my files"), QMessageBox::AcceptRole);
            auto* usePack = dialog->addButton(tr("Use pack versions"), QMessageBox::ResetRole);
            dialog->exec();
            auto* clicked = dialog->clickedButton();
            if (clicked != keepMine && clicked != usePack) {
                emitAborted();
                return;
            }
            if (clicked == usePack) {
                // The pack wins everywhere, including files the user had edited.
                m_keepUserPaths.clear();
                m_skipDownload.clear();
            }
        }

        // Let's remove all duplicated, identical resources!
        for (auto filesIterator = m_files.begin(); filesIterator != m_files.end();) {
            const auto& file = *filesIterator;
            bool erased = false;

            for (auto oldFilesIterator = oldFiles.begin(); oldFilesIterator != oldFiles.end();) {
                const auto& oldFile = *oldFilesIterator;

                if (oldFile.hash == file.hash) {
                    qDebug() << "Removed file at" << file.path << "from list of downloads";
                    filesIterator = m_files.erase(filesIterator);
                    oldFilesIterator = oldFiles.erase(oldFilesIterator);
                    erased = true;
                    break;
                }

                ++oldFilesIterator;
            }

            if (!erased) {
                ++filesIterator;
            }
        }

        QDir oldMinecraftDir(inst->gameRoot());

        // Some files were removed from the old version, and some will be downloaded in an updated version,
        // so we're fine removing them!
        if (!oldFiles.empty()) {
            for (const auto& file : oldFiles) {
                if (!m_keepUserPaths.contains(file.path)) {
                    scheduleToDelete(m_parent, oldMinecraftDir, file.path, true);
                }
            }
        }

        // Remove old overrides, except ones the user has edited since install.
        auto oldOverrides = Override::readOverrides("overrides", oldIndexFolder);
        for (const auto& entry : oldOverrides) {
            if (!m_keepUserPaths.contains(entry)) {
                scheduleToDelete(m_parent, oldMinecraftDir, entry);
            }
        }

        auto oldClientOverrides = Override::readOverrides("client-overrides", oldIndexFolder);
        for (const auto& entry : oldClientOverrides) {
            if (!m_keepUserPaths.contains(entry)) {
                scheduleToDelete(m_parent, oldMinecraftDir, entry);
            }
        }
    } else {
        // We don't have an old index file, so we may duplicate stuff!
        auto* dialog = CustomMessageBox::selectable(m_parent, tr("No index file."),
                                                    tr("We couldn't find a suitable index file for the older version. This may cause some "
                                                       "of the files to be duplicated. Do you want to continue?"),
                                                    QMessageBox::Warning, QMessageBox::Ok | QMessageBox::Cancel);

        if (dialog->exec() == QDialog::DialogCode::Rejected) {
            emitAborted();
            return;
        }
    }

    setOverride(true, inst->id());
    qDebug() << "Will override instance!";

    m_oldInstance = inst;

    // We let it go through the createInstance() stage, just with a couple modifications for updating
    createInstance();
}

void ModrinthCreationTask::planPreservation(BaseInstance* inst, const QString& oldIndexFolder, const std::vector<File>& oldFiles)
{
    const QString gameRoot = inst->gameRoot();

    // The snapshot is authoritative; older instances only have the index, whose
    // hashes cover index-managed files but not pack overrides.
    m_oldBase = PackFileState::read(oldIndexFolder);
    if (m_oldBase.isEmpty()) {
        for (const auto& file : oldFiles) {
            m_oldBase.insert(file.path, file.hash.toHex());
        }
        logWarning(tr("No preservation baseline was found for this instance. Files from older pack overrides may be overwritten."));
    }

    // Capture the new pack's state now, before the dedupe pass drops identical files.
    for (const auto& file : m_files) {
        m_newBaseline.insert(file.path, file.hash.toHex());
    }
    PackFileState::merge(m_newBaseline, PackFileState::hashFolder(FS::PathCombine(m_stagingPath, "overrides")));
    PackFileState::merge(m_newBaseline, PackFileState::hashFolder(FS::PathCombine(m_stagingPath, "client-overrides")));

    for (auto it = m_oldBase.constBegin(); it != m_oldBase.constEnd(); ++it) {
        const auto& path = it.key();
        const QString livePath = FS::PathCombine(gameRoot, path);
        const bool exists = QFile::exists(livePath);
        const QString live = exists ? PackFileState::hashFile(livePath) : QString();
        const bool disabledByUser = !exists && QFile::exists(livePath + ".disabled");
        if (!disabledByUser && (!exists || live == it.value())) {
            continue;
        }

        m_keepUserPaths.insert(path);
        const bool packHasIt = m_newBaseline.contains(path);
        if (packHasIt && m_newBaseline.value(path) != it.value()) {
            // Both sides changed this file: keep the user's copy unless they say otherwise.
            m_conflictingPaths.append(path);
            m_skipDownload.insert(path);
        } else if (!packHasIt) {
            logWarning(tr("Kept your edited file that the pack no longer provides: %1").arg(path));
        }
    }
}

void ModrinthCreationTask::warnAboutIncompatibleUserMods(BaseInstance* inst)
{
    const QDir indexDir(FS::PathCombine(inst->gameRoot(), "mods", ".index"));
    if (!indexDir.exists()) {
        return;
    }

    ModPlatform::ModLoaderTypes expected{};
    if (!m_fabricVersion.isEmpty())
        expected |= ModPlatform::ModLoaderType::Fabric;
    if (!m_quiltVersion.isEmpty())
        expected |= ModPlatform::ModLoaderType::Quilt;
    if (!m_forgeVersion.isEmpty())
        expected |= ModPlatform::ModLoaderType::Forge;
    if (!m_neoForgeVersion.isEmpty())
        expected |= ModPlatform::ModLoaderType::NeoForge;

    for (const auto& entry : QDirListing(indexDir.path(), QDirListing::IteratorFlag::FilesOnly)) {
        const auto fileName = entry.fileName();
        if (!fileName.endsWith(".pw.toml")) {
            continue;
        }
        const auto mod = Packwiz::V1::getIndexForMod(indexDir, fileName.chopped(8));
        if (!mod.isValid() || mod.lockUpdate) {
            continue;
        }
        const bool wrongGame = !mod.mcVersions.isEmpty() && !mod.mcVersions.contains(m_minecraftVersion);
        const bool wrongLoader = expected != 0 && !(mod.loaders & expected);
        if (wrongGame || wrongLoader) {
            logWarning(tr("User-added mod '%1' may be incompatible with the new pack version.").arg(mod.name.isEmpty() ? fileName : mod.name));
        }
    }
}

// https://docs.modrinth.com/docs/modpacks/format_definition/
void ModrinthCreationTask::createInstance()
{
    QString parentFolder(FS::PathCombine(m_stagingPath, "mrpack"));

    QString indexPath = FS::PathCombine(m_stagingPath, "modrinth.index.json");
    if (m_files.empty() && !parseManifest(indexPath, m_files, true, true)) {
        return;
    }

    if (m_newBaseline.isEmpty()) {
        for (const auto& file : m_files) {
            m_newBaseline.insert(file.path, file.hash.toHex());
        }
        PackFileState::merge(m_newBaseline, PackFileState::hashFolder(FS::PathCombine(m_stagingPath, "overrides")));
        PackFileState::merge(m_newBaseline, PackFileState::hashFolder(FS::PathCombine(m_stagingPath, "client-overrides")));
    }

    // Keep index file in case we need it some other time (like when changing versions)
    QString newIndexPlace(FS::PathCombine(parentFolder, "modrinth.index.json"));
    FS::ensureFilePathExists(newIndexPlace);
    FS::move(indexPath, newIndexPlace);

    auto mcPath = FS::PathCombine(m_stagingPath, m_rootPath);

    auto overridePath = FS::PathCombine(m_stagingPath, "overrides");
    if (QFile::exists(overridePath)) {
        // Create a list of overrides in "overrides.txt" inside mrpack/
        Override::createOverrides("overrides", parentFolder, overridePath);

        // Apply the overrides
        if (!FS::move(overridePath, mcPath)) {
            emitFailed(tr("Could not rename the overrides folder:\n") + "overrides");
            return;
        }
    }

    // Do client overrides
    auto clientOverridePath = FS::PathCombine(m_stagingPath, "client-overrides");
    if (QFile::exists(clientOverridePath)) {
        // Create a list of overrides in "client-overrides.txt" inside mrpack/
        Override::createOverrides("client-overrides", parentFolder, clientOverridePath);

        // Apply the overrides
        if (!FS::overrideFolder(mcPath, clientOverridePath)) {
            emitFailed(tr("Could not rename the client overrides folder:\n") + "client overrides");
            return;
        }
    }

    // Files whose user version wins must not be reintroduced by the commit overlay.
    for (const auto& path : m_keepUserPaths) {
        QFile::remove(FS::PathCombine(mcPath, path));
        QFile::remove(FS::PathCombine(mcPath, path + ".disabled"));
        m_newBaseline.remove(path);
    }
    for (const auto& path : m_skipDownload) {
        m_newBaseline.remove(path);
    }
    PackFileState::write(parentFolder, !m_managedVersionId.isEmpty() ? m_managedVersionId : version(), m_newBaseline);

    if (!promptForUntrustedMods()) {
        emitAborted();
        return;
    }

    QString configPath = FS::PathCombine(m_stagingPath, "instance.cfg");
    auto instanceSettings = std::make_unique<INISettingsObject>(configPath);
    m_newInstance = std::make_unique<MinecraftInstance>(m_globalSettings, std::move(instanceSettings), m_stagingPath);

    auto* components = m_newInstance->getPackProfile();
    components->buildingFromScratch();
    components->setComponentVersion("net.minecraft", m_minecraftVersion, true);

    QString loader;
    if (!m_fabricVersion.isEmpty()) {
        components->setComponentVersion("net.fabricmc.fabric-loader", m_fabricVersion);
        loader = ModPlatform::getModLoaderAsString(ModPlatform::ModLoaderType::Fabric);
    }
    if (!m_quiltVersion.isEmpty()) {
        components->setComponentVersion("org.quiltmc.quilt-loader", m_quiltVersion);
        loader = ModPlatform::getModLoaderAsString(ModPlatform::ModLoaderType::Quilt);
    }
    if (!m_forgeVersion.isEmpty()) {
        components->setComponentVersion("net.minecraftforge", m_forgeVersion);
        loader = ModPlatform::getModLoaderAsString(ModPlatform::ModLoaderType::Forge);
    }
    if (!m_neoForgeVersion.isEmpty()) {
        components->setComponentVersion("net.neoforged", m_neoForgeVersion);
        loader = ModPlatform::getModLoaderAsString(ModPlatform::ModLoaderType::NeoForge);
    }

    if (m_instIcon != "default") {
        m_newInstance->setIconKey(m_instIcon);
    } else if (!m_managedId.isEmpty()) {
        m_newInstance->setIconKey("modrinth");
    }

    setManagedPack(m_newInstance.get());
    m_newInstance->setPackUuid(m_packUuid);

    m_newInstance->setName(name());
    m_newInstance->saveNow();

    auto downloadMods = makeShared<NetJob>(tr("Mod Download Modrinth"), APPLICATION->network());

    auto rootModpackPath = FS::PathCombine(m_stagingPath, m_rootPath);
    auto rootModpackUrl = QUrl::fromLocalFile(rootModpackPath);
    // TODO make this work with other sorts of resource
    for (auto& file : m_files) {
        auto fileName = file.path;
        fileName = FS::RemoveInvalidPathChars(fileName);
        if (m_skipDownload.contains(fileName)) {
            continue;
        }
        auto filePath = FS::PathCombine(rootModpackPath, fileName);
        if (!rootModpackUrl.isParentOf(QUrl::fromLocalFile(filePath))) {
            // This means we somehow got out of the root folder, so abort here to prevent exploits
            emitFailed(
                tr("One of the files has a path that leads to an arbitrary location (%1). This is a security risk and isn't allowed.")
                    .arg(fileName));
            return;
        }
        if (fileName.startsWith("mods/")) {
            auto* mod = new Mod(filePath);
            ModDetails d;
            d.mod_id = filePath;
            mod->setDetails(d);
            m_resources.insert(file.hash.toHex(), mod);
        }
        if (file.downloads.empty()) {
            emitFailed(tr("The file '%1' is missing a download link. This is invalid in the pack format.").arg(fileName));
            return;
        }
        qDebug() << "Will try to download" << file.downloads.front() << "to" << filePath;

        Net::ModrinthDownloadMeta meta{ .reason = m_oldInstance.has_value() ? "update" : "modpack",
                                        .gameVersion = m_minecraftVersion,
                                        .loader = loader,
                                        .dependentOn = !m_managedId.isEmpty() ? m_managedVersionId : "" };

        QUrl downloadUrl = file.downloads.dequeue();
        auto dl = Net::ApiRequest::makeFile(downloadUrl, filePath, Net::Request::Option::NoOptions, meta);
        dl->addValidator(new Net::ChecksumValidator(file.hashAlgorithm, file.hash));
        downloadMods->addNetAction(dl);
        if (!file.downloads.empty()) {
            // FIXME: This really needs to be put into a ConcurrentTask of
            // MultipleOptionsTask's , once those exist :)
            auto param = dl.toWeakRef();
            connect(dl.get(), &Task::failed, dl.get(), [&file, filePath, param, downloadMods, meta] {
                QUrl fallbackUrl = file.downloads.dequeue();
                auto ndl = Net::ApiRequest::makeFile(fallbackUrl, filePath, Net::Request::Option::NoOptions, meta);
                ndl->addValidator(new Net::ChecksumValidator(file.hashAlgorithm, file.hash));
                downloadMods->addNetAction(ndl);
                if (auto shared = param.lock()) {
                    shared->succeeded();
                }
            });
        }
    }

    connect(downloadMods.get(), &NetJob::succeeded, this, &ModrinthCreationTask::ensureMetaLoop);
    connect(downloadMods.get(), &NetJob::failed, this, &ModrinthCreationTask::emitFailed);
    connect(downloadMods.get(), &NetJob::aborted, this, &ModrinthCreationTask::emitAborted);
    connect(downloadMods.get(), &NetJob::progress, this, [this](qint64 current, qint64 total) {
        setDetails(tr("%1 out of %2 complete").arg(current).arg(total));
        setProgress(current, total);
    });
    connect(downloadMods.get(), &NetJob::stepProgress, this, &ModrinthCreationTask::propagateStepProgress);

    setStatus(tr("Downloading mods..."));
    m_task = downloadMods;
    setAbortable(true);
    downloadMods->start();
}

bool ModrinthCreationTask::parseManifest(const QString& indexPath, std::vector<File>& files, bool setInternalData, bool showOptionalDialog)
{
    std::vector<File> optionalFiles;
    auto parse = [this, &indexPath, &setInternalData, &files, &optionalFiles] -> Result<> {
        TRY_INTO(const auto& obj, Json::requireObject(indexPath, "modrinth.index.json"))
        TRY_INTO(const auto& formatVersion, Json::requireInteger(obj, "formatVersion", "modrinth.index.json"))
        if (formatVersion != 1) {
            return std::unexpected(QString("Unknown format version: %1").arg(formatVersion));
        }
        TRY_INTO(const auto& game, Json::requireString(obj, "game", "modrinth.index.json"))
        if (game != "minecraft") {
            return std::unexpected("Unknown game: " + game);
        }

        if (setInternalData) {
            if (m_managedVersionId.isEmpty()) {
                m_managedVersionId = obj.value("versionId").toString();
            }
            m_managedName = obj.value("name").toString();
        }

        TRY_INTO(const auto& jsonFiles, Json::requireIsArrayOf<QJsonObject>(obj, "files", "modrinth.index.json"))
        for (const auto& modInfo : jsonFiles) {
            File file;
            TRY_INTO(auto path, Json::requireString(modInfo, "path"))
            file.path = path.replace("\\", "/");

            auto env = modInfo["env"].toObject();
            // 'env' field is optional
            if (!env.isEmpty()) {
                QString support = env["client"].toString("unsupported");
                if (support == "unsupported") {
                    continue;
                }
                if (support == "optional") {
                    file.required = false;
                }
            }

            TRY_INTO(file.hash, Json::requireObject(modInfo, "hashes")
                                    .and_then([](const auto& v) { return Json::requireString(v, "sha512"); })
                                    .and_then([](const auto& v) -> Result<QByteArray> { return QByteArray::fromHex(v.toLatin1()); }))
            file.hashAlgorithm = QCryptographicHash::Sha512;

            // Do not use requireUrl, which uses StrictMode, instead use QUrl's default TolerantMode
            // (as Modrinth seems to incorrectly handle spaces)

            auto downloadArr = modInfo["downloads"].toArray();
            for (auto download : downloadArr) {
                qWarning() << download.toString();
                bool isLast = download.toString() == downloadArr.last().toString();

                auto downloadUrl = QUrl(download.toString());

                if (!downloadUrl.isValid()) {
                    qDebug() << QString("Download URL (%1) for %2 is not a correctly formatted URL").arg(downloadUrl.toString(), file.path);
                    if (isLast && file.downloads.isEmpty()) {
                        return std::unexpected(tr("Download URL for %1 is not a correctly formatted URL").arg(file.path));
                    }
                } else {
                    file.downloads.push_back(downloadUrl);
                }
            }

            (file.required ? files : optionalFiles).push_back(file);
        }

        if (setInternalData) {
            TRY_INTO(const auto& dependencies, Json::requireObject(obj, "dependencies", "modrinth.index.json"))
            for (auto it = dependencies.begin(), end = dependencies.end(); it != end; ++it) {
                QString name = it.key();
                if (name == "minecraft") {
                    TRY_INTO(m_minecraftVersion, Json::requireString(*it, "Minecraft version"))
                } else if (name == "fabric-loader") {
                    TRY_INTO(m_fabricVersion, Json::requireString(*it, "Fabric Loader version"))
                } else if (name == "quilt-loader") {
                    TRY_INTO(m_quiltVersion, Json::requireString(*it, "Quilt Loader version"))
                } else if (name == "forge") {
                    TRY_INTO(m_forgeVersion, Json::requireString(*it, "Forge version"))
                } else if (name == "neoforge") {
                    TRY_INTO(m_neoForgeVersion, Json::requireString(*it, "NeoForge version"))
                } else {
                    return std::unexpected("Unknown dependency type: " + name);
                }
            }
        }
        return {};
    };
    if (auto res = parse(); !res) {
        emitFailed(tr("Could not understand pack index:\n") + res.error());
        return false;
    }
    if (!optionalFiles.empty()) {
        if (showOptionalDialog) {
            QStringList oFiles;
            for (const auto& file : optionalFiles) {
                oFiles.push_back(file.path);
            }
            OptionalModDialog optionalModDialog(m_parent, oFiles);
            if (optionalModDialog.exec() == QDialog::Rejected) {
                emitAborted();
                return false;
            }

            auto selectedMods = optionalModDialog.getResult();
            for (auto file : optionalFiles) {
                if (selectedMods.contains(file.path)) {
                    file.required = true;
                } else {
                    file.path += ".disabled";
                }
                files.push_back(file);
            }
        } else {
            for (auto file : optionalFiles) {
                file.path += ".disabled";
                files.push_back(file);
            }
        }
    }

    return true;
}

void ModrinthCreationTask::ensureMetaLoop()
{
    const QDir folder = FS::PathCombine(m_newInstance->modsRoot(), ".index");
    auto ensureMetadataTask = makeShared<EnsureMetadataTask>(m_resources, folder, ModPlatform::ResourceProvider::MODRINTH);
    ensureMetadataTask->setUpdateLock(true);
    connect(ensureMetadataTask.get(), &Task::succeeded, this, &ModrinthCreationTask::finishInstall);
    connect(ensureMetadataTask.get(), &Task::failed, this, &ModrinthCreationTask::emitFailed);
    connect(ensureMetadataTask.get(), &Task::aborted, this, &ModrinthCreationTask::emitAborted);
    connect(ensureMetadataTask.get(), &Task::progress, this, [this](qint64 current, qint64 total) {
        setDetails(tr("%1 out of %2 complete").arg(current).arg(total));
        setProgress(current, total);
    });
    connect(ensureMetadataTask.get(), &Task::stepProgress, this, &ModrinthCreationTask::propagateStepProgress);

    ensureMetadataTask->start();
    m_task = ensureMetadataTask;
}

bool ModrinthCreationTask::promptForUntrustedMods()
{
    if (m_trustedSource) {
        return true;
    }

    QStringList untrustedMods;

    for (const auto& file : m_files) {
        for (const auto& url : file.downloads) {
            if (url.scheme() != "https" || url.host() != BuildConfig.MODRINTH_DOWNLOAD_HOST) {
                untrustedMods.append(file.path);
                break;
            }
        }
    }

    const QDir mcDir{ FS::PathCombine(m_stagingPath, m_rootPath) };
    const QString modsPath{ FS::PathCombine(m_stagingPath, m_rootPath, "mods") };
    if (QDir(modsPath).exists()) {
        for (const auto& entry :
             QDirListing(modsPath, QDirListing::IteratorFlag::FilesOnly | QDirListing::IteratorFlag::ResolveSymlinks |
                                       QDirListing::IteratorFlag::FollowDirSymlinks | QDirListing::IteratorFlag::Recursive)) {
            untrustedMods.append(mcDir.relativeFilePath(entry.absoluteFilePath()));
        }
    }

    if (untrustedMods.empty()) {
        return true;
    }

    UntrustedModsDialog dialog{ untrustedMods, m_parent };
    return dialog.exec() == QDialog::Accepted;
}

ModrinthCreationTask::ModrinthCreationTask(const QString& stagingPath,
                                           bool trustedSource,
                                           SettingsObject* globalSettings,
                                           QWidget* parent,
                                           QString id,
                                           QString versionId,
                                           QString originalInstanceId)
    : m_parent(parent), m_trustedSource(trustedSource), m_managedId(std::move(id)), m_managedVersionId(std::move(versionId))
{
    setStagingPath(stagingPath);
    setParentSettings(globalSettings);

    m_originalInstanceId = std::move(originalInstanceId);
}

ModrinthCreationTask::~ModrinthCreationTask()
{
    for (auto* resource : m_resources) {
        delete resource;
    }
    m_resources.clear();
}

void ModrinthCreationTask::setManagedPack(BaseInstance* instance)
{
    // Don't add managed info to packs without an ID (most likely imported from ZIP)
    if (!m_managedId.isEmpty()) {
        instance->setManagedPack("modrinth", m_managedId, m_managedName, m_managedVersionId, version());
    } else {
        instance->setManagedPack("modrinth", "", name(), "", "");
    }
}

void ModrinthCreationTask::finishInstall()
{
    // Update information of the already installed instance, if any.
    if (m_oldInstance) {
        setAbortable(false);
        auto* inst = *m_oldInstance;

        // Only change the name if it didn't use a custom name, so that the previous custom name
        // is preserved, but if we're using the original one, we update the version string.
        // NOTE: This needs to come before the setManagedPack call!
        if (inst->name().contains(inst->getManagedPackVersionName()) && inst->name() != name()) {
            if (askForChangingInstanceName(m_parent, inst->name(), name()) == InstanceNameChange::ShouldChange) {
                inst->setName(name());
            }
        }

        setManagedPack(*m_oldInstance);
        (*m_oldInstance)->setPackUuid(m_packUuid);
    }

    if (shouldOverride()) {
        bool backupFailed = false;
        BaseInstance* oldInstance = m_oldInstance.value_or(nullptr);

        setAbortable(false);
        setStatus(tr("Backing up old conflicting files..."));

        const auto backupDir = oldInstance
                                   ? FS::PathCombine(oldInstance->instanceRoot(), "mrpack",
                                                     QString("backup-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss")))
                                   : QString();
        const QDir gameDir(oldInstance ? oldInstance->gameRoot() : QString());

        for (const QString& path : m_filesToRemove) {
            if (!QFile::exists(path) || backupDir.isEmpty()) {
                continue;
            }

            const auto target = FS::PathCombine(backupDir, gameDir.relativeFilePath(path));
            FS::ensureFilePathExists(target);
            qDebug() << "Backing up" << path << "to" << target;

            if (!FS::move(path, target)) {
                qCritical() << "Could not back up" << path;
                backupFailed = true;
            }
        }

        if (backupFailed) {
            emitFailed(tr("Failed to back up old conflicting files."));
            return;
        }
    }
    downloadFiles(m_newInstance.get());
}
