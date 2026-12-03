#pragma once

#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core/tools.h"

namespace aic {

// How one stored secret is shown in the secrets panel. The storage name stays what the tools look up.
// The code knows kinds of names only (a server, a key, GitHub, ...). What one person's servers are called, which
// token is whose, which one leaked: that is theirs, in %APPDATA%\AIControls\secret-labels.json (SecretLabels),
// not in a public repository (03.12.2026: two servers' addresses and their names were here).
struct SecretFace {
    int group = 9;
    int rank = 100;
    std::string heading = "Другое";
    std::string title;
    std::string hint;
    bool leaked = false;
};

// One line of secret-labels.json: {"<secret name>": {"heading": "Серверы", "title": "...", "hint": "...",
// "rank": 0, "leaked": false}}. Every field may be left out: what is missing stays as the code would show it.
struct SecretLabel {
    std::string heading;
    std::string title;
    std::string hint;
    std::optional<int> rank;
    std::optional<bool> leaked;
};

inline std::string SecretKey(std::string_view name) {
    std::string key(name);
    for (char& c : key) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return key;
}

using SecretLabels = std::map<std::string, SecretLabel>;  // by SecretKey(name)

// A file that is not JSON, or a line that is not an object, labels nothing: the panel stays as the code has it.
inline SecretLabels ParseSecretLabels(std::string_view text) {
    SecretLabels labels;
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object()) {
        return labels;
    }
    const auto field = [](const nlohmann::json& line, const char* key) {
        const auto found = line.find(key);
        return found != line.end() && found->is_string() ? found->get<std::string>() : std::string();
    };
    for (const auto& [name, line] : root.items()) {
        if (!line.is_object()) {
            continue;
        }
        SecretLabel label;
        label.heading = field(line, "heading");
        label.title = field(line, "title");
        label.hint = field(line, "hint");
        if (const auto rank = line.find("rank"); rank != line.end() && rank->is_number_integer()) {
            label.rank = rank->get<int>();
        }
        if (const auto leaked = line.find("leaked"); leaked != line.end() && leaked->is_boolean()) {
            label.leaked = leaked->get<bool>();
        }
        labels[SecretKey(name)] = std::move(label);
    }
    return labels;
}

inline bool SecretNameIs(std::string_view name, std::string_view expected) {
    if (name.size() != expected.size()) {
        return false;
    }
    for (size_t i = 0; i < name.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(name[i]);
        const unsigned char b = static_cast<unsigned char>(expected[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

inline bool SecretNameHas(std::string_view name, std::string_view piece) {
    if (piece.empty() || name.size() < piece.size()) {
        return false;
    }
    for (size_t i = 0; i + piece.size() <= name.size(); ++i) {
        if (SecretNameIs(name.substr(i, piece.size()), piece)) {
            return true;
        }
    }
    return false;
}

// The host of "ssh user@host[:port]", without the port. Empty when there is no @.
inline std::string SecretHost(std::string_view sshName) {
    const size_t at = sshName.rfind('@');
    if (at == std::string_view::npos) {
        return {};
    }
    std::string host(sshName.substr(at + 1));
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos && colon + 1 < host.size()) {
        bool port = true;
        for (size_t i = colon + 1; i < host.size(); ++i) {
            if (host[i] < '0' || host[i] > '9') {
                port = false;
                break;
            }
        }
        if (port) {
            host.resize(colon);
        }
    }
    return host;
}

inline SecretFace Face(int group, int rank, std::string heading, std::string title, std::string hint, bool leaked = false) {
    SecretFace face;
    face.group = group;
    face.rank = rank;
    face.heading = std::move(heading);
    face.title = std::move(title);
    face.hint = std::move(hint);
    face.leaked = leaked;
    return face;
}

// The panel's groups, in this order. A heading of one's own goes after them and before «Другое».
inline int SecretGroup(std::string_view heading) {
    static constexpr std::string_view kHeadings[] = {"Серверы", "Ключи SSH", "Подписки", "GitHub",
                                                     "Google Drive", "Cloudflare", "Groq", "Дом"};
    for (size_t i = 0; i < std::size(kHeadings); ++i) {
        if (heading == kHeadings[i]) {
            return static_cast<int>(i);
        }
    }
    return heading == "Другое" ? 9 : 8;
}

// What the name alone says, before anyone's labels.
inline SecretFace DescribeSecretKind(std::string_view name) {
    const std::string server = ServerSecretName(name);
    if (!server.empty() && server == name) {
        return Face(0, 50, "Серверы", server.substr(4), "сервер");
    }
    if (SecretNameIs(name, "id_ed25519") || SecretNameIs(name, "id_rsa") || SecretNameIs(name, "id_ecdsa") ||
        SecretNameIs(name, "SSH_KEY")) {
        return Face(1, 0, "Ключи SSH", "Ключ серверов", std::string(name));
    }
    if (SecretNameIs(name, "WARP")) {
        return Face(2, 0, "Подписки", "WARP", "ключ аккаунта");
    }
    // NAME_SUB: a subscription link, called by what comes before _SUB.
    if (name.size() > 4 && SecretNameIs(name.substr(name.size() - 4), "_SUB")) {
        return Face(2, 10, "Подписки", SecretKey(name.substr(0, name.size() - 4)), "ссылка подписки");
    }
    if (SecretNameIs(name, "GITHUB")) {
        return Face(3, 0, "GitHub", "Токен", "пуш и релизы");
    }
    if (SecretNameIs(name, "GITHUB_OAUTH_ID")) {
        return Face(3, 1, "GitHub", "OAuth ID", "вход через браузер");
    }
    if (SecretNameIs(name, "GITHUB_OAUTH_SECRET")) {
        return Face(3, 2, "GitHub", "OAuth секрет", "вход через браузер");
    }
    if (SecretNameHas(name, "GITHUB")) {
        return Face(3, 50, "GitHub", std::string(name), "GitHub");
    }
    if (SecretNameIs(name, "GDRIVE_CLIENT_ID")) {
        return Face(4, 0, "Google Drive", "Client ID", "приложение Диска");
    }
    if (SecretNameIs(name, "GDRIVE_CLIENT_SECRET")) {
        return Face(4, 1, "Google Drive", "Client secret", "приложение Диска");
    }
    if (SecretNameIs(name, "GDRIVE_REFRESH_TOKEN")) {
        return Face(4, 2, "Google Drive", "Доступ", "refresh token");
    }
    if (SecretNameHas(name, "GDRIVE_")) {
        return Face(4, 50, "Google Drive", std::string(name), "Google Drive");
    }
    if (SecretNameHas(name, "CLOUDFLARE")) {
        return Face(5, 50, "Cloudflare", std::string(name), "Cloudflare");
    }
    if (SecretNameIs(name, "Groq") || SecretNameIs(name, "GROC")) {
        return Face(6, 0, "Groq", "Groq", "голос Whisper");
    }
    // "<address> router": the address is the hint, whatever it is.
    if (SecretNameHas(name, "router")) {
        std::string hint;
        for (const char c : name) {
            if (std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '.' || c == ':') {
                hint += c;
            } else if (!hint.empty()) {
                break;
            }
        }
        return Face(7, 0, "Дом", "Роутер", hint.find('.') != std::string::npos ? hint : std::string(name));
    }
    return Face(9, 100, "Другое", std::string(name), {});
}

// The kind by the name, then the person's own label over it, field by field.
inline SecretFace DescribeSecret(std::string_view name, const SecretLabels& labels = {}) {
    SecretFace face = DescribeSecretKind(name);
    const auto found = labels.find(SecretKey(name));
    if (found == labels.end()) {
        return face;
    }
    const SecretLabel& label = found->second;
    if (!label.heading.empty() && label.heading != face.heading) {
        face.heading = label.heading;
        face.group = SecretGroup(label.heading);
        face.rank = 50;
    }
    if (!label.title.empty()) {
        face.title = label.title;
    }
    if (!label.hint.empty()) {
        face.hint = label.hint;
    }
    if (label.rank) {
        face.rank = *label.rank;
    }
    if (label.leaked) {
        face.leaked = *label.leaked;
    }
    return face;
}

}  // namespace aic
