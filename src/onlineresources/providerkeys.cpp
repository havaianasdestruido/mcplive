/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "providerkeys.hpp"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KSharedConfig>
#include <QUrl>
#include <QUrlQuery>

#ifdef MCPLIVE_HAVE_KWALLET
#include <kwallet.h>
#endif

namespace ProviderKeys {

namespace {

const QString &walletFolder()
{
    static const QString folder = QStringLiteral("mcplive");
    return folder;
}

QString configRead(const QString &group, const QString &key)
{
    if (key.isEmpty()) {
        return QString();
    }
    const KConfigGroup configGroup(KSharedConfig::openConfig(), group);
    return configGroup.readEntry(key, QString());
}

bool configWrite(const QString &group, const QString &key, const QString &value)
{
    if (key.isEmpty() || value.isEmpty()) {
        return false;
    }
    KConfigGroup configGroup(KSharedConfig::openConfig(), group);
    configGroup.writeEntry(key, value);
    configGroup.config()->sync();
    return true;
}

bool configRemove(const QString &group, const QString &key)
{
    if (key.isEmpty()) {
        return false;
    }
    KConfigGroup configGroup(KSharedConfig::openConfig(), group);
    configGroup.deleteEntry(key);
    configGroup.config()->sync();
    return true;
}

#ifdef MCPLIVE_HAVE_KWALLET
// Open the network wallet. With allowPrompt=false this only
// succeeds when the wallet is already open: resolve() runs inside
// searches (including headless MCP) and must never pop an unlock
// dialog. GUI store/write paths pass true (user gesture).
KWallet::Wallet *openWallet(bool allowPrompt)
{
    const QString name = KWallet::Wallet::NetworkWallet();
    if (name.isEmpty()) {
        return nullptr;
    }
    if (!allowPrompt && !KWallet::Wallet::isOpen(name)) {
        return nullptr;
    }
    KWallet::Wallet *wallet = KWallet::Wallet::openWallet(name, 0, KWallet::Wallet::Synchronous);
    if (!wallet || !wallet->isOpen()) {
        delete wallet;
        return nullptr;
    }
    if (!wallet->hasFolder(walletFolder()) && !wallet->createFolder(walletFolder())) {
        delete wallet;
        return nullptr;
    }
    if (!wallet->setFolder(walletFolder())) {
        delete wallet;
        return nullptr;
    }
    return wallet;
}

QString walletRead(const QString &key, bool allowPrompt)
{
    KWallet::Wallet *wallet = openWallet(allowPrompt);
    if (!wallet) {
        return QString();
    }
    QString value;
    if (!wallet->hasEntry(key) || wallet->readPassword(key, value) != 0) {
        value.clear();
    }
    delete wallet;
    return value;
}

bool walletWrite(const QString &key, const QString &value, bool allowPrompt)
{
    KWallet::Wallet *wallet = openWallet(allowPrompt);
    if (!wallet) {
        return false;
    }
    const bool ok = wallet->writePassword(key, value) == 0;
    delete wallet;
    return ok;
}

bool walletRemove(const QString &key)
{
    KWallet::Wallet *wallet = openWallet(false);
    if (!wallet) {
        return false;
    }
    const bool ok = !wallet->hasEntry(key) || wallet->removeEntry(key) == 0;
    delete wallet;
    return ok;
}
#else
QString walletRead(const QString &, bool)
{
    return QString();
}
bool walletWrite(const QString &, const QString &, bool)
{
    return false;
}
bool walletRemove(const QString &)
{
    return false;
}
#endif

} // namespace

bool walletBackendAvailable()
{
#ifdef MCPLIVE_HAVE_KWALLET
    return true;
#else
    return false;
#endif
}

ByokSpec fromJson(const QJsonObject &providerDoc)
{
    ByokSpec spec;
    const QJsonObject byok = providerDoc.value(QStringLiteral("byok")).toObject();
    spec.id = byok.value(QStringLiteral("id")).toString();
    spec.envVar = byok.value(QStringLiteral("env")).toString();
    spec.configKey = byok.value(QStringLiteral("configKey")).toString();
    spec.signupUrl = byok.value(QStringLiteral("signupUrl")).toString();
    spec.required = byok.value(QStringLiteral("required")).toBool(false);
    return spec;
}

QString resolve(const ByokSpec &spec)
{
    if (!spec.isByok()) {
        return QString();
    }
    if (!spec.envVar.isEmpty()) {
        // Trim like storeUserKey() does: a key pasted into a shell
        // profile with surrounding whitespace (or whitespace only)
        // must resolve the same way, not fail auth / look present.
        const QString fromEnv = qEnvironmentVariable(spec.envVar.toUtf8().constData()).trimmed();
        if (!fromEnv.isEmpty()) {
            return fromEnv;
        }
    }
    const QString fromWallet = walletRead(spec.configKey, false).trimmed();
    if (!fromWallet.isEmpty()) {
        return fromWallet;
    }
    const QString legacy = configRead(QStringLiteral("OnlineResourcesKeys"), spec.configKey).trimmed();
    if (!legacy.isEmpty() && walletWrite(spec.configKey, legacy, false)) {
        // Migrated into the open wallet: the plain-config copy goes.
        configRemove(QStringLiteral("OnlineResourcesKeys"), spec.configKey);
    }
    return legacy;
}

KeySource source(const ByokSpec &spec)
{
    if (!spec.isByok()) {
        return KeySource::None;
    }
    if (!spec.envVar.isEmpty() && !qEnvironmentVariable(spec.envVar.toUtf8().constData()).trimmed().isEmpty()) {
        return KeySource::Environment;
    }
    if (!walletRead(spec.configKey, false).isEmpty()) {
        return KeySource::Wallet;
    }
    if (!configRead(QStringLiteral("OnlineResourcesKeys"), spec.configKey).isEmpty()) {
        return KeySource::Stored;
    }
    return KeySource::None;
}

bool storeUserKey(const ByokSpec &spec, const QString &key)
{
    if (!spec.isByok() || spec.configKey.isEmpty() || key.trimmed().isEmpty()) {
        return false;
    }
    if (walletWrite(spec.configKey, key.trimmed(), true)) {
        configRemove(QStringLiteral("OnlineResourcesKeys"), spec.configKey);
        return true;
    }
    return configWrite(QStringLiteral("OnlineResourcesKeys"), spec.configKey, key.trimmed());
}

bool clearUserKey(const ByokSpec &spec)
{
    if (!spec.isByok() || spec.configKey.isEmpty()) {
        return false;
    }
    const bool walletOk = walletRemove(spec.configKey);
    const bool configOk = configRemove(QStringLiteral("OnlineResourcesKeys"), spec.configKey);
    return walletOk || configOk;
}

QString readSecret(const QString &key)
{
    const QString fromWallet = walletRead(key, false);
    if (!fromWallet.isEmpty()) {
        return fromWallet;
    }
    const QString legacy = configRead(QStringLiteral("OnlineResourcesSecrets"), key);
    if (!legacy.isEmpty() && walletWrite(key, legacy, false)) {
        configRemove(QStringLiteral("OnlineResourcesSecrets"), key);
    }
    return legacy;
}

bool writeSecret(const QString &key, const QString &value, bool allowWalletPrompt)
{
    if (key.isEmpty() || value.isEmpty()) {
        return false;
    }
    if (walletWrite(key, value, allowWalletPrompt)) {
        configRemove(QStringLiteral("OnlineResourcesSecrets"), key);
        return true;
    }
    return configWrite(QStringLiteral("OnlineResourcesSecrets"), key, value);
}

bool removeSecret(const QString &key)
{
    const bool walletOk = walletRemove(key);
    const bool configOk = configRemove(QStringLiteral("OnlineResourcesSecrets"), key);
    return walletOk || configOk;
}

QString missingKeyMessage(const QString &providerName, const ByokSpec &spec)
{
    return i18nc("@info", "%1 needs your own API key (none is built in). Create one at %2 and set the %3 environment variable, "
                          "save it in the online-resources panel (stored in KWallet when available), or add %4 to the "
                          "[OnlineResourcesKeys] group of your kdenlive config. If your key is in a locked KWallet, unlock it first.",
                 providerName, spec.signupUrl, spec.envVar, spec.configKey);
}

QString redact(const QString &text, const QString &secret)
{
    if (secret.isEmpty()) {
        return text;
    }
    QString result = text;
    result.replace(secret, QStringLiteral("***"));
    return result;
}

QString redactUrl(const QString &url)
{
    QUrl parsed(url);
    if (!parsed.isValid()) {
        return url;
    }
    static const QStringList secretParams = {QStringLiteral("key"), QStringLiteral("api_key"), QStringLiteral("apikey"),
                                             QStringLiteral("api-key"), QStringLiteral("x-api-key"), QStringLiteral("token"),
                                             QStringLiteral("access_token"), QStringLiteral("refresh_token"),
                                             QStringLiteral("client_secret"), QStringLiteral("subscription_id"),
                                             QStringLiteral("password"), QStringLiteral("secret"), QStringLiteral("authorization"),
                                             QStringLiteral("auth")};
    bool changed = false;
    if (!parsed.password().isEmpty()) {
        parsed.setPassword(QStringLiteral("***")); // userinfo credentials
        changed = true;
    }
    auto redactPairs = [&secretParams, &changed](const QString &pairs) {
        QUrlQuery query(pairs);
        const auto items = query.queryItems(QUrl::FullyDecoded);
        QUrlQuery out;
        for (const auto &item : items) {
            // Case-insensitive, every occurrence: KEY=, and a second
            // key= after a decoy first one, must not slip through.
            if (secretParams.contains(item.first.toLower())) {
                out.addQueryItem(item.first, QStringLiteral("***"));
                changed = true;
            } else {
                out.addQueryItem(item.first, item.second);
            }
        }
        return out.toString(QUrl::FullyEncoded);
    };
    if (parsed.hasQuery()) {
        parsed.setQuery(redactPairs(parsed.query(QUrl::FullyEncoded)));
    }
    if (parsed.hasFragment() && parsed.fragment().contains(QLatin1Char('='))) {
        parsed.setFragment(redactPairs(parsed.fragment(QUrl::FullyEncoded))); // OAuth implicit-flow tokens
    }
    return changed ? parsed.toString() : url;
}

} // namespace ProviderKeys
