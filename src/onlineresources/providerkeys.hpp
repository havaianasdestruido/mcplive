/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QString>

/** Bring-your-own-key (BYOK) resolution for online-resource providers
 *  (mcplive Fase 17, slices a01/a11/a13).
 *
 *  No API key is embedded in the binary for BYOK providers. The user
 *  supplies their own key, resolved in this order:
 *
 *    1. environment variable named in the provider JSON
 *       ("byok": {"env": "MCPLIVE_PEXELS_API_KEY", ...});
 *    2. KWallet (folder "mcplive", entry "byok.configKey") when the
 *       build has KF Wallet and the wallet is open -- resolve()
 *       never prompts, so headless/MCP searches cannot pop a wallet
 *       dialog; a locked wallet simply looks like "no stored key"
 *       until the user unlocks it or saves the key in the GUI;
 *    3. legacy KConfig group "OnlineResourcesKeys" (plain user-only
 *       config file, pre-a13 storage). A legacy hit is migrated to
 *       KWallet and deleted from the config when the wallet is open.
 *
 *  The key is never written to the .kdenlive project file, never
 *  logged and never returned to MCP callers. Environment variables
 *  remain the preferred source for headless use.
 */
namespace ProviderKeys {

struct ByokSpec
{
    QString id;         ///< provider id, e.g. "pexels"; empty = not BYOK
    QString envVar;     ///< e.g. "MCPLIVE_PEXELS_API_KEY"
    QString configKey;  ///< wallet/config entry name, e.g. "pexels_api_key"
    QString signupUrl;  ///< where the user creates their own key
    bool required = false; ///< true: no key => no search request at all

    bool isByok() const
    {
        return !id.isEmpty();
    }
};

/** Parse the optional top-level "byok" object of a provider JSON. */
ByokSpec fromJson(const QJsonObject &providerDoc);

/** Resolve the user's key (env, then open KWallet, then legacy
 *  config with migration). Empty when none is configured. The value
 *  must not be logged. Never prompts for a wallet unlock. */
QString resolve(const ByokSpec &spec);

/** Where resolve() would find the key, without exposing it. The GUI
 *  (a11) shows this so the user knows whether a key is set, and
 *  whether the environment (which wins) is the source. Stored is
 *  the legacy plain-config entry (migrates on next resolve with an
 *  open wallet, or on next GUI save). */
enum class KeySource { None, Environment, Wallet, Stored };
KeySource source(const ByokSpec &spec);

/** Store/clear the user's own key from the GUI. Store prefers
 *  KWallet (prompting is fine here: it is a user gesture) and
 *  deletes any legacy config copy; without KWallet it falls back
 *  to the legacy config group. Clear removes both. The value is
 *  never logged and never written to the project file. */
bool storeUserKey(const ByokSpec &spec, const QString &key);
bool clearUserKey(const ByokSpec &spec);

/** Generic secret slot behind the same backend (OAuth refresh
 *  tokens, a13). Keys are namespaced by the caller, e.g.
 *  "oauth2_refresh_<provider>". Reads never prompt; writes may
 *  prompt only when @p allowWalletPrompt (user gesture). */
QString readSecret(const QString &key);
bool writeSecret(const QString &key, const QString &value, bool allowWalletPrompt = false);
bool removeSecret(const QString &key);

/** True when this build can use KWallet at all (KF Wallet found at
 *  build time). Says nothing about a wallet existing or being open. */
bool walletBackendAvailable();

/** Actionable, secret-free message for GUI/MCP when a required key
 *  is missing. Names the env var, the config entry and signup URL. */
QString missingKeyMessage(const QString &providerName, const ByokSpec &spec);

/** Replace every occurrence of secret in text with "***". For
 *  sanitizing provider error strings/URLs before logging (some
 *  providers take the key as a query parameter). */
QString redact(const QString &text, const QString &secret);

/** Redact credential-looking query parameters (key, api_key,
 *  token, access_token, client_secret, subscription_id, ...) from
 *  a URL string, for logs/errors. The host/path stay visible. */
QString redactUrl(const QString &url);

} // namespace ProviderKeys
