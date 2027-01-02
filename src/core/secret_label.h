#pragma once

#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/tools.h"

namespace aic {

// How one stored secret is shown in the secrets panel. The storage name stays what the tools look up.
// The code knows kinds of names only (a server, a key, GitHub, ...). What one person's servers are called, which
// token is whose, which one leaked: that is theirs, in %APPDATA%\AIControls\secret-labels.json (SecretLabels),
// not in a public repository (03.12.2026: two servers' addresses and their names were here).
struct SecretFace {
    int group = 1;
    int rank = 50;
    std::string heading = "Ключи и токены";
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

// "ssh -p 2222 root@host", the way a hosting's letter gives it, is "root@host:2222". A plain address stays as it is,
// and so does a command with anything else in it: it is no server's name then, and the form says so.
inline std::string ServerFromCommand(std::string_view typed) {
    std::string target;
    std::string port;
    bool portNext = false;
    for (std::string_view rest = typed; !rest.empty();) {
        const size_t space = rest.find(' ');
        const std::string_view word = rest.substr(0, space);
        rest.remove_prefix(space == std::string_view::npos ? rest.size() : space + 1);
        if (word.empty() || (word == "ssh" && target.empty() && port.empty() && !portNext)) {
            continue;
        }
        if (portNext) {
            port = word;
            portNext = false;
        } else if (word == "-p" && port.empty()) {
            portNext = true;
        } else if (word.starts_with("-p") && port.empty()) {
            port = word.substr(2);
        } else if (!word.starts_with('-') && target.empty()) {
            target = word;
        } else {
            return std::string(typed);
        }
    }
    if (target.empty() || portNext) {
        return std::string(typed);
    }
    return port.empty() || port == "22" ? target : target + ":" + port;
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

inline SecretFace Face(int group, int rank, std::string title, std::string hint) {
    static constexpr std::string_view kHeadings[] = {"Серверы", "Ключи и токены", "Подписки"};
    SecretFace face;
    face.group = group;
    face.rank = rank;
    face.heading = kHeadings[group];
    face.title = std::move(title);
    face.hint = std::move(hint);
    return face;
}

// The panel's groups, in this order: servers, keys and tokens, subscriptions. A heading of one's own goes after them
// and before «Другое». Every service had a group of its own once, mostly of one row: a label that names such a group
// means the keys.
inline int SecretGroup(std::string_view heading) {
    if (heading == "Серверы") {
        return 0;
    }
    for (const std::string_view keys :
         {"Ключи и токены", "Ключи SSH", "GitHub", "Google Drive", "Cloudflare", "Groq", "Дом"}) {
        if (heading == keys) {
            return 1;
        }
    }
    if (heading == "Подписки") {
        return 2;
    }
    return heading == "Другое" ? 9 : 8;
}

// What the name alone says, before anyone's labels. The hint is what tells two alike apart: a server's address, and
// for the rest the stored name, which is what a command asks for.
inline SecretFace DescribeSecretKind(std::string_view name) {
    const std::string stored(name);
    const std::string server = ServerSecretName(name);
    if (!server.empty() && server == name) {
        return Face(0, 50, server.substr(4), server.substr(4));
    }
    if (SecretNameIs(name, "WARP")) {
        return Face(2, 0, "WARP", "ключ аккаунта");
    }
    // NAME_SUB: a subscription link, called by what comes before _SUB.
    if (name.size() > 4 && SecretNameIs(name.substr(name.size() - 4), "_SUB")) {
        return Face(2, 10, stored.substr(0, stored.size() - 4), stored);
    }
    struct Known {
        std::string_view name;
        std::string_view title;
        int rank;
    };
    static constexpr Known kKnown[] = {
        {"GITHUB", "GitHub", 0},
        {"GITHUB_OAUTH_ID", "GitHub: OAuth ID", 1},
        {"GITHUB_OAUTH_SECRET", "GitHub: OAuth секрет", 2},
        {"GDRIVE_CLIENT_ID", "Google Drive: Client ID", 10},
        {"GDRIVE_CLIENT_SECRET", "Google Drive: Client secret", 11},
        {"GDRIVE_REFRESH_TOKEN", "Google Drive: доступ", 12},
        {"GROQ_API_KEY", "Groq", 30},
        {"Groq", "Groq", 30},
        {"GROC", "Groq", 30},
        {"GEMINI_API_KEY", "Gemini", 31},
        {"OPENROUTER_API_KEY", "OpenRouter", 32},
        {"CEREBRAS_API_KEY", "Cerebras", 33},
        {"MISTRAL_API_KEY", "Mistral", 34},
        {"DEEPSEEK_API_KEY", "DeepSeek", 35},
        {"DASHSCOPE_API_KEY", "Qwen", 36},
        {"id_ed25519", "Ключ SSH", 40},
        {"id_rsa", "Ключ SSH", 40},
        {"id_ecdsa", "Ключ SSH", 40},
        {"SSH_KEY", "Ключ SSH", 40},
    };
    for (const Known& known : kKnown) {
        if (SecretNameIs(name, known.name)) {
            return Face(1, known.rank, std::string(known.title), stored);
        }
    }
    if (SecretNameHas(name, "GITHUB")) {
        return Face(1, 5, "GitHub", stored);
    }
    if (SecretNameHas(name, "GDRIVE_")) {
        return Face(1, 15, "Google Drive", stored);
    }
    if (SecretNameHas(name, "CLOUDFLARE")) {
        return Face(1, 20, "Cloudflare", stored);
    }
    if (SecretNameHas(name, "router")) {
        return Face(1, 45, "Роутер", stored);
    }
    return Face(1, 50, stored, stored);
}

// What a pasted value is, by how its maker begins it: the name the tools look it up by, and whose it is in words.
// Empty for anything else.
struct SecretGuess {
    std::string_view name;
    std::string_view whose;  // after «Похоже на»
};

inline SecretGuess GuessSecret(std::string_view value) {
    struct Sign {
        std::string_view begins;
        SecretGuess guess;
    };
    static constexpr Sign kSigns[] = {
        {"ghp_", {"GITHUB", "токен GitHub"}},
        {"gho_", {"GITHUB", "токен GitHub"}},
        {"github_pat_", {"GITHUB", "токен GitHub"}},
        {"gsk_", {"GROQ_API_KEY", "ключ Groq"}},
        {"AIza", {"GEMINI_API_KEY", "ключ Gemini"}},
        {"sk-or-", {"OPENROUTER_API_KEY", "ключ OpenRouter"}},
        {"csk-", {"CEREBRAS_API_KEY", "ключ Cerebras"}},
        {"vless://", {"HOME_SUB", "подписку"}},
        {"vmess://", {"HOME_SUB", "подписку"}},
        {"trojan://", {"HOME_SUB", "подписку"}},
        {"ss://", {"HOME_SUB", "подписку"}},
    };
    for (const Sign& sign : kSigns) {
        if (value.starts_with(sign.begins)) {
            return sign.guess;
        }
    }
    return {};
}

// secret-labels.json with the title one secret is shown under: `from` is the name it was stored by (the same as `to`
// when it was not renamed), and its line goes over to `to` whole. An empty title takes the title out. Everything else
// in the file stays as it was written. Nothing comes back for a file that is not such a file: it is not ours to spoil.
inline std::optional<std::string> WithSecretTitle(std::string_view text, std::string_view from, std::string_view to,
                                                  std::string_view title) {
    using Ordered = nlohmann::ordered_json;
    Ordered root = Ordered::object();
    if (text.find_first_not_of(" \t\r\n") != std::string_view::npos) {
        root = Ordered::parse(text, nullptr, false);
        if (!root.is_object()) {
            return std::nullopt;
        }
    }
    Ordered line = Ordered::object();
    Ordered kept = Ordered::object();
    for (auto& [name, value] : root.items()) {
        const std::string key = SecretKey(name);
        if (key == SecretKey(from)) {
            if (value.is_object()) {
                line = value;
            }
        } else if (key != SecretKey(to)) {
            kept[name] = value;
        }
    }
    if (title.empty()) {
        line.erase("title");
    } else {
        line["title"] = std::string(title);
    }
    if (!line.empty()) {
        kept[std::string(to)] = std::move(line);
    }
    return kept.dump(2, ' ', false, Ordered::error_handler_t::replace) + "\n";
}

// The kind by the name, then the person's own label over it, field by field.
inline SecretFace DescribeSecret(std::string_view name, const SecretLabels& labels = {}) {
    SecretFace face = DescribeSecretKind(name);
    const auto found = labels.find(SecretKey(name));
    if (found == labels.end()) {
        return face;
    }
    const SecretLabel& label = found->second;
    if (const int group = SecretGroup(label.heading); !label.heading.empty() && (group != face.group || group == 8)) {
        face.heading = group == 1 ? "Ключи и токены" : label.heading;
        face.group = group;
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
