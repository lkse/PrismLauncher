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

#include "ModrinthOAuth.h"

#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <QUuid>

#include "Application.h"
#include "Json.h"
#include "settings/SettingsObject.h"
#include "net/NetJob.h"
#include "net/RawHeaderProxy.h"
#include "net/Request.h"

namespace {
// Default OAuth application credentials (registered at
// modrinth.com/settings/applications). Desktop apps cannot keep a client
// secret confidential, so these are public in the shipped binary.
// Users can override both via Settings -> Services -> Modrinth.
constexpr const char* DEFAULT_CLIENT_ID = "AQ5qKjoX";
constexpr const char* DEFAULT_CLIENT_SECRET = "Lz2P10qic7KNDGR8F4jl3l27Uil1tIUo";

// Modrinth validates redirect URIs by exact match, so the loopback port is fixed
// and must match the URI registered on the OAuth application.
constexpr quint16 REDIRECT_PORT = 19531;
constexpr const char* AUTHORIZE_URL = "https://modrinth.com/auth/authorize";
constexpr const char* TOKEN_URL = "https://api.modrinth.com/_internal/oauth/token";
constexpr const char* USER_URL = "https://api.modrinth.com/v2/user";
// Developer-oriented scopes: user reads (incl. preferences) plus project/version
// management. The OAuth app must be registered with at least these scopes;
// SHARED_INSTANCE_* scopes are added when shared-instance support lands.
constexpr const char* SCOPES = "USER_READ+PROJECT_READ+PROJECT_WRITE+VERSION_READ+VERSION_WRITE";

QString oauthClientId()
{
    const QString configured = APPLICATION->settings()->get("ModrinthOAuthClientID").toString();
    return configured.isEmpty() ? QString(DEFAULT_CLIENT_ID) : configured;
}

QString oauthClientSecret()
{
    const QString configured = APPLICATION->settings()->get("ModrinthOAuthClientSecret").toString();
    return configured.isEmpty() ? QString(DEFAULT_CLIENT_SECRET) : configured;
}
}  // namespace

ModrinthOAuth::ModrinthOAuth(QObject* parent) : QObject(parent)
{
    connect(&m_loginTimer, &QTimer::timeout, this, &ModrinthOAuth::onLoginTimerTimeout);
}

ModrinthOAuth::~ModrinthOAuth() noexcept
{
    stopListening();
    if (m_task) {
        m_task->abort();
    }
}

bool ModrinthOAuth::isLoggedIn() const
{
    return !storedToken().isEmpty();
}

QString ModrinthOAuth::storedToken()
{
    const QString token = APPLICATION->settings()->get("ModrinthOAuthToken").toString();
    if (token.isEmpty()) {
        return {};
    }
    const auto expiry = QDateTime::fromString(APPLICATION->settings()->get("ModrinthOAuthTokenExpiry").toString(), Qt::ISODate);
    if (!expiry.isValid() || QDateTime::currentDateTime() >= expiry) {
        return {};
    }
    return token;
}

QString ModrinthOAuth::accessToken() const
{
    return storedToken();
}

QString ModrinthOAuth::username() const
{
    return APPLICATION->settings()->get("ModrinthOAuthUsername").toString();
}

void ModrinthOAuth::startLogin()
{
    if (m_loginInProgress) {
        return;
    }
    const QString clientId = oauthClientId();
    const QString clientSecret = oauthClientSecret();

    m_server = new QTcpServer(this);
    if (!m_server->listen(QHostAddress::LocalHost, REDIRECT_PORT)) {
        fail(tr("Could not listen on 127.0.0.1:%1 (port in use?).").arg(REDIRECT_PORT));
        return;
    }
    connect(m_server, &QTcpServer::newConnection, this, &ModrinthOAuth::onNewConnection);

    m_state = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_loginInProgress = true;
    m_loginTimer.start(10 * 60 * 1000);  // matches the server-side code expiry

    QUrlQuery query;
    query.addQueryItem("response_type", "code");
    query.addQueryItem("client_id", clientId);
    query.addQueryItem("scope", SCOPES);
    query.addQueryItem("state", m_state);
    query.addQueryItem("redirect_uri", QString("http://127.0.0.1:%1/callback").arg(REDIRECT_PORT));
    QUrl authorizeUrl(AUTHORIZE_URL);
    authorizeUrl.setQuery(query);

    emit loginStatus(tr("Waiting for browser authorization..."));
    QDesktopServices::openUrl(authorizeUrl);
}

void ModrinthOAuth::logout()
{
    APPLICATION->settings()->set("ModrinthOAuthToken", QString());
    APPLICATION->settings()->set("ModrinthOAuthTokenExpiry", QString());
    APPLICATION->settings()->set("ModrinthOAuthUsername", QString());
    emit loggedOut();
}

void ModrinthOAuth::stopListening()
{
    m_loginTimer.stop();
    if (m_server) {
        disconnect(m_server, &QTcpServer::newConnection, this, &ModrinthOAuth::onNewConnection);
        m_server->close();
        // defer destruction: the triggering socket may still have its "you can
        // close this window" response to flush; deleting it synchronously here
        // drops the buffered write and the browser shows ERR_EMPTY_RESPONSE
        QTcpServer* server = m_server;
        m_server = nullptr;
        QTimer::singleShot(0, server, &QObject::deleteLater);
    }
}

void ModrinthOAuth::fail(const QString& reason)
{
    stopListening();
    if (m_task) {
        m_task->abort();
    }
    m_loginInProgress = false;
    emit loginFailed(reason);
}

void ModrinthOAuth::onNewConnection()
{
    QTcpSocket* socket = m_server->nextPendingConnection();
    if (!socket) {
        return;
    }
    connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
        // accumulate until headers are complete: a single readAll() is not
        // guaranteed to hold the whole request, and a truncated query would
        // fail the state check below
        QByteArray buffer = socket->property("buffer").toByteArray() + socket->readAll();
        socket->setProperty("buffer", buffer);
        if (!buffer.contains("\r\n\r\n") && !buffer.contains("\n\n")) {
            return;
        }

        const QByteArray firstLine = buffer.split('\n').first();
        // plain QUrl on purpose: fromUserInput() treats the request target as a
        // file path and percent-encodes the '?' (and '&') away, losing the query
        const QUrl url(QString::fromUtf8(firstLine.split(' ').value(1)));
        const QUrlQuery query(url.query());

        // ignore unrelated connections (favicon, speculative preconnects, port
        // scans): only the OAuth callback itself has a /callback path
        if (!url.path().startsWith("/callback")) {
            qDebug() << "ModrinthOAuth: ignoring connection to" << url.path();
            socket->disconnectFromHost();
            return;
        }

        // the authorize page probes the redirect URI itself before consenting,
        // which shows up as a bare /callback with no query: not our callback
        if (query.isEmpty()) {
            qDebug() << "ModrinthOAuth: ignoring param-less callback ping; firstLine:" << firstLine << "parsed query:" << url.query();
            socket->disconnectFromHost();
            return;
        }

        qDebug() << "ModrinthOAuth: callback state matches:" << (query.queryItemValue("state") == m_state)
                 << "has code:" << query.hasQueryItem("code") << "error:" << query.queryItemValue("error");

        socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n<html><body>You can close this window.</body></html>");
        socket->disconnectFromHost();

        if (!query.hasQueryItem("state") || query.queryItemValue("state") != m_state) {
            fail(tr("Authorization callback state mismatch."));
            return;
        }
        if (query.hasQueryItem("error")) {
            fail(tr("Authorization failed: %1").arg(query.queryItemValue("error")));
            return;
        }
        stopListening();
        exchangeToken(query.queryItemValue("code"));
    });
}

void ModrinthOAuth::onLoginTimerTimeout()
{
    fail(tr("Authorization timed out."));
}

void ModrinthOAuth::exchangeToken(const QString& code)
{
    emit loginStatus(tr("Exchanging authorization code..."));

    const QString clientId = oauthClientId();
    QUrlQuery form;
    form.addQueryItem("grant_type", "authorization_code");
    form.addQueryItem("code", code);
    form.addQueryItem("redirect_uri", QString("http://127.0.0.1:%1/callback").arg(REDIRECT_PORT));
    form.addQueryItem("client_id", clientId);
    const auto payload = form.query(QUrl::FullyEncoded).toUtf8();

    const QString clientSecret = oauthClientSecret();
    auto headers = QList<Net::HeaderPair>{
        { "Content-Type", "application/x-www-form-urlencoded" },
        { "Accept", "application/json" },
        { "Authorization", QString("Bearer %1").arg(clientSecret).toUtf8() },
        { "User-Agent", APPLICATION->getUserAgent().toUtf8() },
    };
    auto [request, response] = Net::Request::makeByteArray(QUrl(TOKEN_URL), payload);
    m_request = request;
    m_request->addHeaderProxy(std::make_unique<Net::RawHeaderProxy>(headers));

    m_task.reset(new NetJob("ModrinthOAuthToken", APPLICATION->network()));
    m_task->setAskRetry(false);
    m_task->addNetAction(m_request);
    connect(m_task.get(), &Task::finished, this, [this, response] { tokenExchangeFinished(response); });
    m_task->start();
}

void ModrinthOAuth::tokenExchangeFinished(QByteArray* response)
{
    if (m_request->error() != QNetworkReply::NoError || !m_request->wasSuccessful()) {
        qWarning() << "ModrinthOAuth: token exchange failed:" << m_request->error() << m_request->errorString();
        fail(tr("Token exchange failed: %1").arg(m_request->errorString()));
        return;
    }
    auto doc = Json::requireObject(*response, "token response");
    if (!doc) {
        fail(tr("Failed to parse token response: %1").arg(doc.error()));
        return;
    }
    const auto obj = doc.value();
    const QString token = obj["access_token"].toString();
    const qint64 expiresIn = obj["expires_in"].toInt();
    if (token.isEmpty() || expiresIn <= 0) {
        fail(tr("Token response was incomplete."));
        return;
    }
    APPLICATION->settings()->set("ModrinthOAuthToken", token);
    APPLICATION->settings()->set("ModrinthOAuthTokenExpiry", QDateTime::currentDateTime().addSecs(expiresIn).toString(Qt::ISODate));
    // defer: creating the next NetJob inside this task's finished signal would
    // delete the emitting task mid-delivery (QObject), which crashes Qt
    QTimer::singleShot(0, this, &ModrinthOAuth::fetchUser);
}

void ModrinthOAuth::fetchUser()
{
    const QString token = APPLICATION->settings()->get("ModrinthOAuthToken").toString();
    auto headers = QList<Net::HeaderPair>{
        { "Accept", "application/json" },
        { "Authorization", QString("Bearer %1").arg(token).toUtf8() },
        { "User-Agent", APPLICATION->getUserAgent().toUtf8() },
    };
    auto [request, response] = Net::Request::makeByteArray(QUrl(USER_URL));
    m_request = request;
    m_request->addHeaderProxy(std::make_unique<Net::RawHeaderProxy>(headers));

    m_task.reset(new NetJob("ModrinthOAuthUser", APPLICATION->network()));
    m_task->setAskRetry(false);
    m_task->addNetAction(m_request);
    connect(m_task.get(), &Task::finished, this, [this, response] { userFetchFinished(response); });
    m_task->start();
}

void ModrinthOAuth::userFetchFinished(QByteArray* response)
{
    m_loginInProgress = false;
    if (m_request->error() != QNetworkReply::NoError || !m_request->wasSuccessful()) {
        qWarning() << "ModrinthOAuth: user fetch failed:" << m_request->error() << m_request->errorString();
        fail(tr("Failed to fetch user: %1").arg(m_request->errorString()));
        return;
    }
    auto doc = Json::requireObject(*response, "user response");
    if (!doc) {
        fail(tr("Failed to parse user response: %1").arg(doc.error()));
        return;
    }
    const QString username = doc.value()["username"].toString();
    APPLICATION->settings()->set("ModrinthOAuthUsername", username);
    emit loggedIn(username);
}
