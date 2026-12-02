// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *  Copyright (C) 2026 the PrismLauncher contributors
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

#pragma once

#include <QObject>
#include <QTimer>

#include "net/NetJob.h"
#include "net/Request.h"

// Desktop OAuth client for Modrinth (Authorization Code grant + loopback
// redirect). Follows the same patterns as the Microsoft auth steps:
// NetJob/Net::Request for HTTP, timers for timeouts, settings for state.
class ModrinthOAuth : public QObject {
    Q_OBJECT
   public:
    explicit ModrinthOAuth(QObject* parent = nullptr);
    ~ModrinthOAuth() noexcept override;

    void startLogin();
    void logout();

    // Valid stored OAuth token, or empty if none/expired. Single source of
    // truth for the ModrinthOAuthToken settings; Application delegates here.
    static QString storedToken();

    bool isLoggedIn() const;
    QString accessToken() const;
    QString username() const;

   signals:
    void loggedIn(const QString& username);
    void loggedOut();
    void loginFailed(const QString& reason);
    void loginStatus(const QString& status);

   private slots:
    void onNewConnection();
    void onLoginTimerTimeout();
    void tokenExchangeFinished(QByteArray* response);
    void userFetchFinished(QByteArray* response);

   private:
    void stopListening();
    void fail(const QString& reason);
    void exchangeToken(const QString& code);
    void fetchUser();

    QTcpServer* m_server = nullptr;
    QTimer m_loginTimer;
    NetJob::Ptr m_task;
    Net::Request::Ptr m_request;
    QString m_state;
    bool m_loginInProgress = false;
};
