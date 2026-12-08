#include "core.h"
#include "app/logger.h"

#include <curl/curl.h>

#include <iostream>
#include <mutex>

// Generic upstream account-password login adapter.
//
// An upstream is any application that keeps its own account database and
// exposes an internal verify endpoint (contract below); it is fully described
// by UpstreamConfig, so no application is special-cased in code. When a local
// UniSSO login fails, the credentials are proxied to the upstream; a verified
// account is matched by bound identity (user_identities.provider == cfg.id),
// then by email; either way the just-verified password is adopted so
// subsequent logins stay local. Mirrors the sse:: JIT model.
//
// Verify endpoint contract (POST {cfg.apiBase}{cfg.verifyPath}):
//   request : header cfg.authHeader: cfg.proxySecret
//             body {"login": "...", "password": "..."}
//   response: 200 {"code":200,"account":{"id":<number|string>,"email":"...",
//                                          "username":"..."}}
//             401 {"code":401,...} on bad credentials (error is passed through
//                 as "invalid_credentials" when code==401)

namespace {

struct HttpResult {
    long status = 0;
    std::string body;
};

size_t writeCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

HttpResult httpRequest(const std::string& url, const std::string& method,
                       const std::string& body, const std::string& contentType,
                       const std::vector<std::string>& headers) {
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
    HttpResult result;
    CURL* curl = curl_easy_init();
    if (!curl) return result;

    struct curl_slist* list = nullptr;
    if (!contentType.empty()) {
        list = curl_slist_append(list, ("Content-Type: " + contentType).c_str());
    }
    for (const auto& header : headers) list = curl_slist_append(list, header.c_str());

    char errorBuffer[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    if (code != CURLE_OK && result.body.empty()) {
        result.body = errorBuffer[0] ? errorBuffer : curl_easy_strerror(code);
    }
    curl_slist_free_all(list);
    curl_easy_cleanup(curl);
    return result;
}

}  // namespace

namespace upstream {

bool verify(const UpstreamConfig& cfg, const std::string& login,
            const std::string& password, Profile& profile, std::string& error) {
    std::map<std::string, JsonValue> body;
    body["login"] = JsonValue(util::trim(login));
    body["password"] = JsonValue(password);
    HttpResult result = httpRequest(cfg.apiBase + cfg.verifyPath, "POST",
                                    JsonValue(body).toJson(), "application/json",
                                    {cfg.authHeader + ": " + cfg.proxySecret});
    std::map<std::string, JsonValue> obj;
    if (!jsonx::parseObject(result.body, obj)) {
        error = "upstream_invalid_response";
        return false;
    }
    auto codeIt = obj.find("code");
    int code = 0;
    if (codeIt != obj.end()) {
        if (codeIt->second.getType() == JsonValue::NUMBER)
            code = static_cast<int>(codeIt->second.asNumber());
        else if (codeIt->second.getType() == JsonValue::STRING) {
            try { code = std::stoi(codeIt->second.asString()); } catch (...) {}
        }
    }
    if (code != 200) {
        // 401 invalid credentials is the common "wrong password" case; the
        // caller treats it as a normal failure, everything else gets logged.
        error = code == 401 ? "invalid_credentials"
                            : jsonx::getString(obj, "msg", "upstream_verify_failed");
        return false;
    }
    auto account = obj.count("account") ? obj["account"].asObject()
                                        : std::map<std::string, JsonValue>{};
    // Account ids are upstream-local and may arrive as a JSON number.
    if (account.count("id")) {
        const auto& idv = account["id"];
        if (idv.getType() == JsonValue::NUMBER)
            profile.accountId = std::to_string(static_cast<long long>(idv.asNumber()));
        else if (idv.getType() == JsonValue::STRING)
            profile.accountId = idv.asString();
    }
    profile.email = util::lower(util::trim(jsonx::getString(account, "email")));
    profile.username = jsonx::getString(account, "username");
    if (profile.accountId.empty()) {
        error = "upstream_userid_missing";
        return false;
    }
    return true;
}

std::optional<User> upsertUser(const UpstreamConfig& cfg, const Profile& profile,
                               const std::string& password, std::string* rejectReason) {
    // ① Bound identity hit: the upstream account already belongs to a user.
    auto existing = std::optional<User>{};
    auto rows = Db::query(
        "SELECT user_id FROM user_identities WHERE provider=" + Db::quote(cfg.id) +
        " AND provider_user_id=" + Db::quote(profile.accountId) + " AND is_active=1 LIMIT 1");
    if (!rows.empty()) existing = repo::findUserById(rows.front().at("user_id"));

    // ② Email match: bind the upstream identity to the local account.
    if (!existing && !profile.email.empty()) {
        auto byEmail = repo::findUserByEmail(profile.email);
        if (byEmail) {
            // The upstream just verified this password server-side (bcrypt over
            // its own accounts table) and the account was registered with a
            // verified email: binding is safe. The just-verified password is
            // adopted so future logins work locally without another proxy
            // round-trip.
            Db::exec(
                "INSERT INTO user_identities (id,user_id,provider,provider_user_id,"
                "provider_username,provider_email,is_active,created_at,updated_at) VALUES (" +
                Db::quote(util::uuid4()) + "," + Db::quote(byEmail->id) + "," +
                Db::quote(cfg.id) + "," + Db::quote(profile.accountId) + "," +
                Db::nullable(profile.username) + "," + Db::nullable(profile.email) +
                ",1,NOW(),NOW())");
            applog::access("[upstream:" + cfg.id + "] bound account_id=" +
                           profile.accountId + " to user " + byEmail->id);
            existing = repo::findUserById(byEmail->id);
        }
    }

    // ③ No match anywhere: create a fresh local account.
    if (!existing) {
        User user;
        user.id = util::uuid4();
        user.email = profile.email;
        if (user.email.empty()) user.email = profile.accountId + "@" + cfg.id + ".local";
        user.passwordHash = password::hash(password.empty() ? util::randomToken(32) : password);
        std::string baseName = util::trim(profile.username);
        if (baseName.size() > 64) baseName.resize(64);
        auto clash = Db::query(
            "SELECT id FROM users WHERE username=" + Db::quote(baseName) + " LIMIT 1");
        if (baseName.empty() || !clash.empty()) baseName = cfg.id + "_" + profile.accountId;
        user.username = baseName;
        user.emailVerified = true;
        user.isActive = true;
        if (!repo::createUser(user)) return std::nullopt;
        Db::exec(
            "INSERT INTO user_identities (id,user_id,provider,provider_user_id,"
            "provider_username,provider_email,is_active,created_at,updated_at) VALUES (" +
            Db::quote(util::uuid4()) + "," + Db::quote(user.id) + "," + Db::quote(cfg.id) +
            "," + Db::quote(profile.accountId) + "," + Db::nullable(profile.username) +
            "," + Db::nullable(profile.email) + ",1,NOW(),NOW())");
        applog::access("[upstream:" + cfg.id + "] jitted account_id=" +
                       profile.accountId + " as user " + user.id);
        existing = repo::findUserById(user.id);
    } else if (!password.empty()) {
        // Keep the UniSSO password in sync with what just got verified
        // upstream, so local logins stop hitting the proxy path.
        Db::exec("UPDATE users SET password_hash=" + Db::quote(password::hash(password)) +
                 ", updated_at=NOW() WHERE id=" + Db::quote(existing->id));
        existing = repo::findUserById(existing->id);
    }
    return existing;
}

}  // namespace upstream
