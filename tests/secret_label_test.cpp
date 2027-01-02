// How a secret is labelled in the panel. Exit code 0: all passed.
// Addresses are documentation ones (RFC 5737): a person's own servers are in their labels file, not here.
#include <iostream>
#include <string>

#include "core/secret_label.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

}  // namespace

int main() {
    const aic::SecretLabels labels = aic::ParseSecretLabels(R"({
        "ssh root@203.0.113.10": {"title": "Первый", "hint": "203.0.113.10", "rank": 0},
        "SSH ROOT@198.51.100.7": {"title": "Второй", "rank": 1},
        "OLD_TOKEN": {"heading": "Cloudflare", "title": "Старый", "hint": "не работает", "leaked": true},
        "NOTES": {"heading": "Свои"},
        "broken": "not an object",
        "id_ed25519": {"rank": "not a number", "leaked": "no"}
    })");
    Expect(labels.size() == 5, "a line that is not an object is skipped");
    Expect(aic::ParseSecretLabels("not json").empty() && aic::ParseSecretLabels("[1,2]").empty(),
           "a file that is not an object labels nothing");

    Expect(aic::ServerFromCommand("root@203.0.113.10") == "root@203.0.113.10" &&
               aic::ServerFromCommand("ssh root@203.0.113.10:2222") == "root@203.0.113.10:2222" &&
               aic::ServerFromCommand("ssh root@203.0.113.10 -p 2222") == "root@203.0.113.10:2222" &&
               aic::ServerFromCommand("ssh  -p2222 root@203.0.113.10") == "root@203.0.113.10:2222" &&
               aic::ServerFromCommand("ssh root@203.0.113.10 -p 22") == "root@203.0.113.10",
           "a server out of an ssh command");
    Expect(aic::ServerFromCommand("ssh -i key root@203.0.113.10") == "ssh -i key root@203.0.113.10" &&
               aic::ServerFromCommand("ssh root@203.0.113.10 -p") == "ssh root@203.0.113.10 -p" &&
               aic::ServerFromCommand("ssh").compare("ssh") == 0 && aic::ServerFromCommand("").empty(),
           "a command with more in it stays as it was");

    const aic::SecretFace first = aic::DescribeSecret("ssh root@203.0.113.10", labels);
    const aic::SecretFace second = aic::DescribeSecret("ssh root@198.51.100.7", labels);
    const aic::SecretFace bare = aic::DescribeSecret("ssh root@203.0.113.10");
    const aic::SecretFace otherServer = aic::DescribeSecret("ssh root@10.0.0.8", labels);
    const aic::SecretFace key = aic::DescribeSecret("id_ed25519", labels);
    const aic::SecretFace warp = aic::DescribeSecret("WARP");
    const aic::SecretFace sub = aic::DescribeSecret("EXAMPLE_SUB");
    const aic::SecretFace github = aic::DescribeSecret("GITHUB");
    const aic::SecretFace drive = aic::DescribeSecret("GDRIVE_REFRESH_TOKEN");
    const aic::SecretFace cloud = aic::DescribeSecret("CLOUDFLARE_TOKEN");
    const aic::SecretFace old = aic::DescribeSecret("old_token", labels);
    const aic::SecretFace groq = aic::DescribeSecret("Groq");
    const aic::SecretFace groc = aic::DescribeSecret("GROC");
    const aic::SecretFace router = aic::DescribeSecret("10.1.2.1 router");
    const aic::SecretFace notes = aic::DescribeSecret("NOTES", labels);
    const aic::SecretFace other = aic::DescribeSecret("mystery", labels);

    Expect(first.group == 0 && first.title == "Первый" && first.hint == "203.0.113.10" && first.rank == 0,
           "a labelled server");
    Expect(second.group == 0 && second.title == "Второй" && second.hint == "root@198.51.100.7" &&
               second.rank > first.rank,
           "a label is found whatever the case, and what it leaves out stays");
    Expect(bare.title == "root@203.0.113.10" && bare.hint == bare.title && bare.rank == 50,
           "without labels a server keeps user@host");
    Expect(otherServer.group == 0 && otherServer.title == "root@10.0.0.8", "an unknown server keeps user@host");
    Expect(key.group == 1 && key.title == "Ключ SSH" && key.hint == "id_ed25519" && key.rank == 40 && !key.leaked,
           "fields of the wrong type are ignored");
    Expect(warp.group == 2 && sub.group == 2 && sub.title == "EXAMPLE" && sub.hint == "EXAMPLE_SUB" &&
               warp.rank < sub.rank,
           "subscriptions");
    Expect(!warp.leaked && !sub.leaked && !github.leaked && !cloud.leaked && !router.leaked && !groq.leaked,
           "nothing is marked leaked by the code");
    Expect(github.group == 1 && github.title == "GitHub" && github.hint == "GITHUB" &&
               aic::DescribeSecret("GITHUB_OAUTH_SECRET").rank > aic::DescribeSecret("GITHUB_OAUTH_ID").rank &&
               aic::DescribeSecret("GITHUB_OAUTH_SECRET").rank < drive.rank,
           "github stays together, before the rest");
    Expect(drive.group == 1 && drive.title == "Google Drive: доступ" && drive.hint == "GDRIVE_REFRESH_TOKEN",
           "drive refresh token");
    Expect(cloud.group == 1 && cloud.title == "Cloudflare" && cloud.hint == "CLOUDFLARE_TOKEN", "a cloudflare name");
    Expect(old.group == 1 && old.heading == "Ключи и токены" && old.title == "Старый" && old.hint == "не работает" &&
               old.leaked,
           "a service's own group of before means the keys, and a label marks a secret leaked");
    Expect(groq.title == "Groq" && groc.title == "Groq" && aic::DescribeSecret("GROQ_API_KEY").title == "Groq" &&
               groc.hint == "GROC",
           "groq by any of its names");
    Expect(router.group == 1 && router.title == "Роутер" && router.hint == "10.1.2.1 router", "a router");
    Expect(notes.group == 8 && notes.heading == "Свои" && notes.title == "NOTES", "a heading of one's own");
    Expect(other.group == 1 && other.title == "mystery" && other.hint == other.title, "anything else is a key");
    Expect(aic::DescribeSecret("x", aic::ParseSecretLabels(R"({"x": {"heading": "Другое"}})")).group == 9,
           "«Другое» only when a label says so");
    Expect(aic::SecretHost("ssh root@10.0.0.8:2222") == "10.0.0.8", "a port is not part of the host");
    Expect(aic::DescribeSecret("ssh root@10.0.0.8:2222").title == "root@10.0.0.8:2222", "a server with a port");

    // A pasted value is known by how it begins. The values are made up.
    Expect(aic::GuessSecret("ghp_abc").name == "GITHUB" && aic::GuessSecret("github_pat_abc").name == "GITHUB",
           "a GitHub token");
    Expect(aic::GuessSecret("gsk_abc").name == "GROQ_API_KEY" && aic::GuessSecret("sk-or-v1-abc").name == "OPENROUTER_API_KEY",
           "a Groq and an OpenRouter key");
    Expect(aic::GuessSecret("vless://id@host").name == "HOME_SUB", "a subscription");
    Expect(aic::GuessSecret("hello").name.empty() && aic::GuessSecret("").name.empty(), "anything else is not guessed");

    // The title typed in the form goes into the file and nothing else in it changes.
    const std::string file = R"({"SSH root@203.0.113.10": {"rank": 3, "title": "Старое"}, "NOTES": {"heading": "Свои"}})";
    const std::string server = "ssh root@203.0.113.10";
    const std::string moved = "ssh root@203.0.113.11";
    const aic::SecretLabels named = aic::ParseSecretLabels(aic::WithSecretTitle(file, server, server, "Прод").value_or(""));
    Expect(named.size() == 2 && named.at(server).title == "Прод" && named.at(server).rank == 3 &&
               named.at("notes").heading == "Свои",
           "a title is changed, the rest stays");
    const aic::SecretLabels renamed = aic::ParseSecretLabels(aic::WithSecretTitle(file, server, moved, "Прод").value_or(""));
    Expect(!renamed.contains(server) && renamed.at(moved).title == "Прод" && renamed.at(moved).rank == 3,
           "the label goes with a renamed server");
    const aic::SecretLabels untitled = aic::ParseSecretLabels(aic::WithSecretTitle(file, server, server, "").value_or(""));
    Expect(untitled.at(server).title.empty() && untitled.at(server).rank == 3, "an empty title takes it out");
    Expect(aic::ParseSecretLabels(aic::WithSecretTitle("", server, server, "Прод").value_or("")).at(server).title == "Прод",
           "a file that is not there yet");
    Expect(aic::ParseSecretLabels(aic::WithSecretTitle("", server, server, "").value_or("x")).empty(),
           "nothing to say: an empty file");
    Expect(!aic::WithSecretTitle("not json", server, server, "Прод"), "a file that is not one is left alone");
    return failures == 0 ? 0 : 1;
}
