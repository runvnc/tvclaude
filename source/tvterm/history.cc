#include "history.h"

#include <algorithm>
#include <map>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

namespace
{

struct CacheEntry
{
    time_t mtime {0};
    off_t size {0};
    PastSession session;
    bool hasContent {false};
};

std::map<std::string, CacheEntry> cache;

void appendUtf8(std::string &out, unsigned cp)
{
    if (cp < 0x80)
        out += (char) cp;
    else if (cp < 0x800)
    {
        out += (char) (0xC0 | (cp >> 6));
        out += (char) (0x80 | (cp & 0x3F));
    }
    else
    {
        out += (char) (0xE0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    }
}

// Reads the JSON string starting just after its opening quote.
std::string jsonString(const char *p, const char *end)
{
    std::string out;
    while (p < end && *p != '"')
    {
        if (*p == '\\' && p + 1 < end)
        {
            ++p;
            switch (*p)
            {
                case 'n': case 'r': case 't': out += ' '; break;
                case 'u':
                    if (p + 4 < end)
                    {
                        char hex[5] = {p[1], p[2], p[3], p[4], 0};
                        unsigned cp = (unsigned) strtoul(hex, nullptr, 16);
                        if (cp < 0xD800 || cp > 0xDFFF) // Skip surrogate halves.
                            appendUtf8(out, cp);
                        p += 4;
                    }
                    break;
                default: out += *p; break;
            }
            ++p;
        }
        else
            out += *p++;
    }
    return out;
}

// The value of the last `"key":"..."` in the text, or empty.
std::string lastValue(const std::string &text, const char *key)
{
    std::string needle = std::string("\"") + key + "\":\"";
    size_t at = text.rfind(needle);
    if (at == std::string::npos)
        return {};
    const char *p = text.data() + at + needle.size();
    return jsonString(p, text.data() + text.size());
}

// Claude Code files a session under its folder with every character other
// than a letter or digit replaced by '-'.
std::string projectKey(const std::string &dir)
{
    std::string k = dir;
    for (char &c : k)
        if (!isalnum((unsigned char) c))
            c = '-';
    return k;
}

// The folder the session belongs to: the recorded `cwd` that matches its
// project folder (a session may have moved), else the first one.
std::string sessionDir(const std::string &text, const std::string &project)
{
    static const std::string needle = "\"cwd\":\"";
    std::string first;
    for (size_t at = text.find(needle); at != std::string::npos;
         at = text.find(needle, at + 1))
    {
        const char *p = text.data() + at + needle.size();
        std::string cwd = jsonString(p, text.data() + text.size());
        if (projectKey(cwd) == project)
            return cwd;
        if (first.empty())
            first = cwd;
    }
    return first;
}

void readSession(const std::string &path, const std::string &project,
                 const std::string &id, CacheEntry &entry)
{
    entry.session = {};
    entry.hasContent = false;
    FILE *f = fopen(path.c_str(), "r");
    if (!f)
        return;
    std::string text;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        text.append(buf, n);
    fclose(f);

    PastSession &s = entry.session;
    s.kind = SessionKind::Claude;
    s.id = id;
    s.cwd = sessionDir(text, project);
    s.title = lastValue(text, "customTitle");
    if (s.title.empty())
        s.title = lastValue(text, "aiTitle");
    if (s.title.empty())
        s.title = lastValue(text, "lastPrompt");
    entry.hasContent = !s.cwd.empty() && !s.title.empty();
}

bool isUuid(const std::string &s)
{
    if (s.size() < 8)
        return false;
    for (char c : s)
        if (!isxdigit((unsigned char) c) && c != '-')
            return false;
    return true;
}

void readAntigravitySession(const std::string &path, const std::string &id, CacheEntry &entry)
{
    entry.session = {};
    entry.hasContent = false;
    FILE *f = fopen(path.c_str(), "r");
    if (!f)
        return;
    // The first user prompt is near the top of transcript.jsonl.
    char buf[32768];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    std::string text(buf, n);

    size_t at = text.find("\"type\":\"USER_INPUT\"");
    if (at == std::string::npos)
        return;
    size_t contentAt = text.find("\"content\":\"", at);
    if (contentAt == std::string::npos)
        return;
    const char *p = text.data() + contentAt + 11;
    std::string prompt = jsonString(p, text.data() + text.size());

    // Strip the <USER_REQUEST>...</USER_REQUEST> wrapper when present.
    static const std::string openTag = "<USER_REQUEST>";
    static const std::string closeTag = "</USER_REQUEST>";
    size_t s = prompt.find(openTag);
    if (s != std::string::npos)
    {
        s += openTag.size();
        size_t e = prompt.find(closeTag, s);
        prompt = e == std::string::npos ? prompt.substr(s) : prompt.substr(s, e - s);
    }
    // Collapse runs of whitespace and trim.
    std::string clean;
    bool inSpace = true;
    for (unsigned char c : prompt)
    {
        if (isspace(c))
        {
            if (!inSpace)
            {
                clean += ' ';
                inSpace = true;
            }
        }
        else
        {
            clean += (char) c;
            inSpace = false;
        }
    }
    if (!clean.empty() && clean.back() == ' ')
        clean.pop_back();
    if (clean.empty())
        return;

    PastSession &ps = entry.session;
    ps.kind = SessionKind::Antigravity;
    ps.id = id;
    ps.title = std::move(clean);
    entry.hasContent = true;
}

} // namespace

std::vector<PastSession> listPastSessions(size_t limit)
{
    std::vector<PastSession> list;
    const char *home = getenv("HOME");
    if (!home)
        return list;
    // Find every history file and its time first (cheap), then read only
    // the newest ones until `limit` have something to show: the files can
    // add up to hundreds of megabytes.
    struct File { SessionKind kind; std::string path, project, id; time_t mtime; off_t size; };
    std::vector<File> files;
    std::string root = std::string(home) + "/.claude/projects";
    if (DIR *projects = opendir(root.c_str()))
    {
        while (dirent *p = readdir(projects))
        {
            if (p->d_name[0] == '.')
                continue;
            std::string dir = root + "/" + p->d_name;
            DIR *d = opendir(dir.c_str());
            if (!d)
                continue;
            while (dirent *e = readdir(d))
            {
                std::string name = e->d_name;
                if (name.size() < 7 || name.compare(name.size() - 6, 6, ".jsonl") != 0)
                    continue;
                std::string path = dir + "/" + name;
                struct stat st;
                if (stat(path.c_str(), &st) != 0)
                    continue;
                files.push_back({SessionKind::Claude, path, p->d_name,
                                 name.substr(0, name.size() - 6), st.st_mtime, st.st_size});
            }
            closedir(d);
        }
        closedir(projects);
    }
    std::string agyRoot = std::string(home) + "/.gemini/antigravity-cli/brain";
    if (DIR *brain = opendir(agyRoot.c_str()))
    {
        while (dirent *e = readdir(brain))
        {
            if (e->d_name[0] == '.')
                continue;
            std::string id = e->d_name;
            if (!isUuid(id))
                continue;
            std::string path = agyRoot + "/" + id + "/.system_generated/logs/transcript.jsonl";
            struct stat st;
            if (stat(path.c_str(), &st) != 0)
                continue;
            files.push_back({SessionKind::Antigravity, path, {}, id, st.st_mtime, st.st_size});
        }
        closedir(brain);
    }
    std::sort(files.begin(), files.end(), [] (auto &a, auto &b) {
        return a.mtime > b.mtime;
    });
    for (auto &f : files)
    {
        if (list.size() >= limit)
            break;
        CacheEntry &entry = cache[f.path];
        if (entry.mtime != f.mtime || entry.size != f.size)
        {
            entry.mtime = f.mtime;
            entry.size = f.size;
            if (f.kind == SessionKind::Antigravity)
                readAntigravitySession(f.path, f.id, entry);
            else
                readSession(f.path, f.project, f.id, entry);
        }
        if (entry.hasContent)
        {
            PastSession s = entry.session;
            s.modified = f.mtime;
            list.push_back(std::move(s));
        }
    }
    return list;
}

static std::string findHistoryFile(const std::string &dir, const std::string &id)
{
    const char *home = getenv("HOME");
    if (!home || id.empty())
        return {};
    std::string root = std::string(home) + "/.claude/projects";
    std::string file = "/" + id + ".jsonl";
    struct stat st;
    std::string path = root + "/" + projectKey(dir) + file;
    if (stat(path.c_str(), &st) == 0)
        return path;
    // Claude may have filed it under another spelling of the folder.
    std::string found;
    if (DIR *projects = opendir(root.c_str()))
    {
        while (dirent *p = readdir(projects))
        {
            if (p->d_name[0] == '.')
                continue;
            path = root + "/" + p->d_name + file;
            if (stat(path.c_str(), &st) == 0)
            {
                found = path;
                break;
            }
        }
        closedir(projects);
    }
    return found;
}

bool ConversationTitle::update(const std::string &dir, const std::string &newId)
{
    if (newId != id)
    {
        *this = {};
        id = newId;
    }
    if (path.empty())
    {
        // The file appears with the first message; look again now and then.
        time_t now = time(nullptr);
        if (id.empty() || now - lastLookup < 3)
            return false;
        lastLookup = now;
        path = findHistoryFile(dir, id);
        if (path.empty())
            return false;
    }
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size == offset)
        return false;
    if (st.st_size < offset)  // Rewritten: read it again.
    {
        offset = 0;
        partial.clear();
    }
    FILE *f = fopen(path.c_str(), "r");
    if (!f)
        return false;
    fseeko(f, offset, SEEK_SET);
    std::string text = std::move(partial);
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        text.append(buf, n);
        offset += n;
    }
    fclose(f);
    // Keep an unfinished last line for next time.
    size_t end = text.rfind('\n');
    partial = text.substr(end == std::string::npos ? 0 : end + 1);
    text.resize(end == std::string::npos ? 0 : end + 1);

    std::string v;
    if (!(v = lastValue(text, "customTitle")).empty()) custom = v;
    if (!(v = lastValue(text, "aiTitle")).empty()) ai = v;
    if (!(v = lastValue(text, "lastPrompt")).empty()) prompt = v;
    const std::string &best = !custom.empty() ? custom : !ai.empty() ? ai : prompt;
    if (best == title)
        return false;
    title = best;
    return true;
}

std::string ageText(time_t when)
{
    time_t now = time(nullptr);
    long d = (long) difftime(now, when);
    char buf[32];
    if (d < 60)
        return "now";
    if (d < 3600)
        snprintf(buf, sizeof(buf), "%ldm", d / 60);
    else if (d < 86400)
        snprintf(buf, sizeof(buf), "%ldh", d / 3600);
    else if (d < 7 * 86400)
        snprintf(buf, sizeof(buf), "%ldd", d / 86400);
    else
    {
        struct tm tm;
        localtime_r(&when, &tm);
        strftime(buf, sizeof(buf), "%b %e", &tm);
    }
    return buf;
}
