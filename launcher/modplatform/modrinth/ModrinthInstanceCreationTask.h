#pragma once

#include <optional>

#include <QByteArray>
#include <QCryptographicHash>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QVector>

#include "BaseInstance.h"
#include "InstanceTask.h"
#include "modplatform/helpers/PackFileState.h"

class Resource;

class ModrinthCreationTask final : public InstanceTask {
    Q_OBJECT
    struct File {
        QString path;

        QCryptographicHash::Algorithm hashAlgorithm;
        QByteArray hash;
        QQueue<QUrl> downloads;
        bool required = true;
    };

   public:
    ModrinthCreationTask(const QString& stagingPath,
                         bool trustedSource,
                         SettingsObject* globalSettings,
                         QWidget* parent,
                         QString id,
                         QString versionId = {},
                         QString originalInstanceId = {});
    ~ModrinthCreationTask() override;

    bool abort() override;

    void createInstance();
    void executeTask() override;

   private slots:
    void finishInstall();

   private:
    bool parseManifest(const QString&, std::vector<File>&, bool setInternalData = true, bool showOptionalDialog = true);

    void ensureMetaLoop();
    void setManagedPack(BaseInstance* instance);

    /// Decide which pack files the user changed, so they are not overwritten on update.
    void planPreservation(BaseInstance* inst, const QString& oldIndexFolder, const std::vector<File>& oldFiles);
    void warnAboutIncompatibleUserMods(BaseInstance* inst);

    [[nodiscard]] bool promptForUntrustedMods();

   private:
    QWidget* m_parent = nullptr;
    bool m_trustedSource;

    QString m_minecraftVersion, m_fabricVersion, m_quiltVersion, m_forgeVersion, m_neoForgeVersion;
    QString m_managedId, m_managedVersionId, m_managedName;

    // Stable identity from the mrpack sidecar (or generated for packs without one).
    QString m_packUuid;

    // Preservation policy for this update.
    PackFileState::FileHashes m_oldBase;
    PackFileState::FileHashes m_newBaseline;
    QSet<QString> m_keepUserPaths;
    QSet<QString> m_skipDownload;
    QStringList m_conflictingPaths;

    std::vector<File> m_files;
    Task::Ptr m_task;

    std::optional<BaseInstance*> m_oldInstance;
    std::unique_ptr<MinecraftInstance> m_newInstance;

    QString m_rootPath = "minecraft";

    QHash<QString, Resource*> m_resources;
};
