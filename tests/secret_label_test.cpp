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
    const aic::SecretFace bareRouter = aic::DescribeSecret("router");
    const aic::SecretFace notes = aic::DescribeSecret("NOTES", labels);
    const aic::SecretFace other = aic::DescribeSecret("mystery", labels);

    Expect(first.group == 0 && first.title == "Первый" && first.hint == "203.0.113.10" && first.rank == 0,
           "a labelled server");
    Expect(second.group == 0 && second.title == "Второй" && second.hint == "сервер" && second.rank > first.rank,
           "a label is found whatever the case, and what it leaves out stays");
    Expect(bare.title == "root@203.0.113.10" && bare.hint == "сервер" && bare.rank == 50,
           "without labels a server keeps user@host");
    Expect(otherServer.group == 0 && otherServer.title == "root@10.0.0.8", "an unknown server keeps user@host");
    Expect(key.group == 1 && key.heading == "Ключи SSH" && key.hint == "id_ed25519" && key.rank == 0 && !key.leaked,
           "fields of the wrong type are ignored");
    Expect(warp.group == 2 && sub.group == 2 && sub.title == "example" && sub.hint == "ссылка подписки" &&
               warp.rank < sub.rank,
           "subscriptions");
    Expect(!warp.leaked && !sub.leaked && !github.leaked && !cloud.leaked && !router.leaked && !groq.leaked,
           "nothing is marked leaked by the code");
    Expect(github.group == 3 && aic::DescribeSecret("GITHUB_OAUTH_ID").group == 3 &&
               aic::DescribeSecret("GITHUB_OAUTH_SECRET").rank > aic::DescribeSecret("GITHUB_OAUTH_ID").rank,
           "github stays together");
    Expect(drive.group == 4 && drive.title == "Доступ", "drive refresh token");
    Expect(cloud.group == 5 && cloud.title == "CLOUDFLARE_TOKEN", "a cloudflare name");
    Expect(old.group == 5 && old.heading == "Cloudflare" && old.title == "Старый" && old.hint == "не работает" &&
               old.leaked,
           "a label moves a name into a group and marks it leaked");
    Expect(groq.group == 6 && groc.group == 6 && groq.hint == "голос Whisper", "groq and GROC are one group");
    Expect(router.group == 7 && router.title == "Роутер" && router.hint == "10.1.2.1", "home router by its address");
    Expect(bareRouter.group == 7 && bareRouter.hint == "router", "a router without an address");
    Expect(notes.group == 8 && notes.heading == "Свои" && notes.title == "NOTES", "a heading of one's own");
    Expect(other.group == 9 && other.title == "mystery" && other.hint.empty(), "anything else");
    Expect(first.group < key.group && key.group < warp.group && warp.group < github.group &&
               github.group < drive.group && drive.group < cloud.group && cloud.group < groq.group &&
               groq.group < router.group && router.group < notes.group && notes.group < other.group,
           "groups stay in the panel order");
    Expect(aic::SecretHost("ssh root@10.0.0.8:2222") == "10.0.0.8", "a port is not part of the host");
    Expect(aic::DescribeSecret("ssh root@10.0.0.8:2222").title == "root@10.0.0.8:2222" &&
               aic::DescribeSecret("ssh root@10.0.0.8:2222").hint == "сервер",
           "an unknown server with a port");
    return failures == 0 ? 0 : 1;
}
