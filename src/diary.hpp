// Diary data and text formatting, no game code, so it can be tested on its own.
#pragma once
#include <algorithm>
#include <cstdint>
#include <charconv>
#include <ctime>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace diary {

struct Entry {
    int id = 0;
    std::string name;
    std::string creator;
    int face = 6;           // difficulty number used by GJDifficultySprite
    int attempts = 0;
    int64_t date = 0;       // unix time, 0 = beaten before the mod was installed
    double seconds = 0;     // time played, 0 = unknown
    bool partial = false;   // was played before the mod started counting
};

inline bool blank(std::string const& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

// The game sometimes keeps a beaten level without its name or creator
inline bool needsInfo(Entry const& e) { return blank(e.name) || blank(e.creator); }

inline std::string shownName(Entry const& e) {
    return blank(e.name) ? "Level " + std::to_string(e.id) : e.name;
}

inline std::string shownCreator(Entry const& e) {
    return blank(e.creator) ? "Unknown" : e.creator;
}

enum class Sort { Newest, Hardest, Attempts, Time };

// Easy, medium, hard, insane, extreme from the game's face numbers
inline int rank(int face) {
    switch (face) {
        case 7: return 1;
        case 8: return 2;
        case 6: return 3;
        case 9: return 4;
        case 10: return 5;
        default: return 0;
    }
}

inline int faceFor(int demonDifficulty) {
    switch (demonDifficulty) {
        case 3: return 7;
        case 4: return 8;
        case 5: return 9;
        case 6: return 10;
        default: return 6;
    }
}

struct Info {
    std::string name;
    std::string creator;
    int face = 0; // 0 = not a demon, so leave the face alone
};

inline std::vector<std::string_view> split(std::string_view text, char by) {
    std::vector<std::string_view> parts;
    while (true) {
        auto at = text.find(by);
        parts.push_back(text.substr(0, at));
        if (at == std::string_view::npos) return parts;
        text.remove_prefix(at + 1);
    }
}

inline int toInt(std::string_view text) {
    int value = 0;
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

// Reads the server's search answer: "levels#creators#songs#...", keyed by level ID
inline std::map<int, Info> parseSearch(std::string_view response) {
    std::map<int, Info> found;
    auto sections = split(response, '#');
    if (sections.size() < 2) return found; // an error like "-1"

    std::map<int, std::string> creators;
    for (auto creator : split(sections[1], '|')) {
        auto parts = split(creator, ':'); // userID:username:accountID
        if (parts.size() >= 2) creators[toInt(parts[0])] = std::string(parts[1]);
    }

    for (auto level : split(sections[0], '|')) {
        auto parts = split(level, ':'); // key:value:key:value
        std::map<int, std::string_view> keys;
        for (size_t i = 0; i + 1 < parts.size(); i += 2) keys[toInt(parts[i])] = parts[i + 1];

        auto id = toInt(keys[1]);
        if (id <= 0) continue;
        Info info;
        info.name = std::string(keys[2]);
        if (auto it = creators.find(toInt(keys[6])); it != creators.end()) info.creator = it->second;
        if (toInt(keys[17]) != 0) info.face = faceFor(toInt(keys[43]));
        found[id] = info;
    }
    return found;
}

// Fills in what is missing, returns true if anything changed
inline bool fillMissing(std::vector<Entry>& list, std::map<int, Info> const& found) {
    bool changed = false;
    for (auto& e : list) {
        auto it = found.find(e.id);
        if (it == found.end() || !needsInfo(e)) continue;
        if (blank(e.name) && !blank(it->second.name)) { e.name = it->second.name; changed = true; }
        if (blank(e.creator) && !blank(it->second.creator)) { e.creator = it->second.creator; changed = true; }
        if (it->second.face != 0 && it->second.face != e.face) { e.face = it->second.face; changed = true; }
    }
    return changed;
}

inline void sort(std::vector<Entry>& list, Sort by) {
    std::stable_sort(list.begin(), list.end(), [by](Entry const& a, Entry const& b) {
        switch (by) {
            case Sort::Hardest:
                if (rank(a.face) != rank(b.face)) return rank(a.face) > rank(b.face);
                break;
            case Sort::Attempts:
                if (a.attempts != b.attempts) return a.attempts > b.attempts;
                break;
            case Sort::Time:
                if (a.seconds != b.seconds) return a.seconds > b.seconds;
                break;
            default: break;
        }
        return a.date > b.date;
    });
}

// The game may or may not have added this session's attempts to the total yet
inline int totalAttempts(int before, int saved, int session) {
    return saved > before ? saved : before + std::max(session, 1);
}

inline std::string number(int64_t value) {
    auto text = std::to_string(value);
    for (int at = static_cast<int>(text.size()) - 3; at > 0; at -= 3) text.insert(at, ",");
    return text;
}

inline std::string duration(double seconds) {
    auto total = static_cast<int64_t>(seconds);
    if (total <= 0) return "?";
    if (total < 60) return std::to_string(total) + "s";
    auto minutes = total / 60;
    if (minutes < 60) return std::to_string(minutes) + "m";
    return number(minutes / 60) + "h " + std::to_string(minutes % 60) + "m";
}

inline std::string date(int64_t time, std::string const& format) {
    if (time <= 0) return "Before the diary";
    auto raw = static_cast<std::time_t>(time);
    auto local = std::localtime(&raw);
    if (!local) return "?";
    char const* pattern = "%d/%m/%Y";
    if (format == "12/31/2026") pattern = "%m/%d/%Y";
    else if (format == "2026-12-31") pattern = "%Y-%m-%d";
    char text[32];
    std::strftime(text, sizeof(text), pattern, local);
    return text;
}

}
