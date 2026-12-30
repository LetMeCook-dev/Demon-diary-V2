#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <Geode/ui/Button.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>
#include <chrono>
#include "diary.hpp"

using namespace geode::prelude;

template <>
struct matjson::Serialize<diary::Entry> {
    static Result<diary::Entry> fromJson(matjson::Value const& value) {
        diary::Entry e;
        e.id = static_cast<int>(value["id"].asInt().unwrapOr(0));
        if (e.id == 0) return Err("entry has no level ID");
        e.name = value["name"].asString().unwrapOr("Unknown");
        e.creator = value["creator"].asString().unwrapOr("");
        e.face = static_cast<int>(value["face"].asInt().unwrapOr(6));
        e.attempts = static_cast<int>(value["attempts"].asInt().unwrapOr(0));
        e.date = value["date"].asInt().unwrapOr(0);
        e.seconds = value["seconds"].asDouble().unwrapOr(0);
        e.partial = value["partial"].asBool().unwrapOr(false);
        return Ok(e);
    }

    static matjson::Value toJson(diary::Entry const& e) {
        return matjson::makeObject({
            { "id", e.id },
            { "name", e.name },
            { "creator", e.creator },
            { "face", e.face },
            { "attempts", e.attempts },
            { "date", e.date },
            { "seconds", e.seconds },
            { "partial", e.partial },
        });
    }
};

namespace {
    // ---- Saving ----

    std::vector<diary::Entry> loadDiary() {
        std::vector<diary::Entry> list;
        auto saved = Mod::get()->getSavedValue<matjson::Value>("demons", matjson::Value::array());
        if (!saved.isArray()) return list;
        // One by one, so a single broken entry can't lose the whole diary
        for (auto const& value : saved) {
            if (auto entry = value.as<diary::Entry>()) list.push_back(entry.unwrap());
        }
        return list;
    }

    void saveDiary(std::vector<diary::Entry> const& list) {
        auto array = matjson::Value::array();
        for (auto const& entry : list) array.push(matjson::Value(entry));
        Mod::get()->setSavedValue("demons", array);
        if (auto result = Mod::get()->saveData(); !result) {
            log::error("Could not save the diary: {}", result.unwrapErr());
        }
    }

    bool hasLevel(std::vector<diary::Entry> const& list, int id) {
        return std::any_of(list.begin(), list.end(), [id](auto const& e) { return e.id == id; });
    }

    // Rated online demons and RobTop's own demons, not levels from the editor
    bool isDemon(GJGameLevel* level) {
        return level && level->m_levelID.value() > 0
            && level->m_levelType != GJLevelType::Editor
            && level->m_demon.value() > 0 && level->m_stars.value() > 0;
    }

    diary::Entry makeEntry(GJGameLevel* level) {
        diary::Entry e;
        e.id = level->m_levelID.value();
        e.name = std::string(level->m_levelName);
        e.creator = level->m_levelType == GJLevelType::Main ? "RobTop" : std::string(level->m_creatorName);
        e.face = diary::faceFor(level->m_demonDifficulty);
        e.attempts = level->m_attempts.value();
        return e;
    }

    // Adds demons that were already beaten. They get no date, since the game doesn't save one.
    std::vector<diary::Entry> loadWithOldDemons() {
        auto list = loadDiary();
        auto before = list.size();
        if (auto levels = GameLevelManager::get()->getCompletedLevels(false)) {
            for (auto level : CCArrayExt<GJGameLevel*>(levels)) {
                if (isDemon(level) && level->m_normalPercent.value() >= 100
                    && !hasLevel(list, level->m_levelID.value())) {
                    list.push_back(makeEntry(level));
                }
            }
        }
        if (list.size() != before) saveDiary(list);
        return list;
    }

    // Asks the server for the names of levels the game saved without one
    arc::Future<std::map<int, diary::Info>> lookUp(std::vector<int> ids) {
        std::map<int, diary::Info> found;
        for (size_t start = 0; start < ids.size(); start += 50) {
            std::string list;
            for (size_t i = start; i < std::min(start + 50, ids.size()); i++) {
                if (!list.empty()) list += ',';
                list += std::to_string(ids[i]);
            }

            web::WebRequest req;
            req.userAgent(""); // the server rejects requests that have one
            req.header("Content-Type", "application/x-www-form-urlencoded");
            req.timeout(asp::Duration::fromSecs(30));
            req.bodyString(fmt::format(
                "secret=Wmfd2893gb7&gameVersion=22&binaryVersion=47&type=10&str={}", list
            ));
            auto res = co_await req.post("https://www.boomlings.com/database/getGJLevels21.php");
            if (!res.ok()) {
                log::warn("Could not look up level names (HTTP {})", res.code());
                break;
            }
            auto text = res.string().unwrapOr("");
            found.merge(diary::parseSearch(text));
        }
        co_return found;
    }

    struct PlayTime {
        double seconds = 0;
        bool partial = false;
    };

    std::optional<PlayTime> loadTime(int id) {
        auto all = Mod::get()->getSavedValue<matjson::Value>("playtime", matjson::Value::object());
        auto key = std::to_string(id);
        if (!all.isObject() || !all.contains(key)) return std::nullopt;
        return PlayTime {
            all[key]["seconds"].asDouble().unwrapOr(0),
            all[key]["partial"].asBool().unwrapOr(false)
        };
    }

    void saveTime(int id, PlayTime const& time) {
        auto all = Mod::get()->getSavedValue<matjson::Value>("playtime", matjson::Value::object());
        if (!all.isObject()) all = matjson::Value::object();
        all[std::to_string(id)] = matjson::makeObject({
            { "seconds", time.seconds }, { "partial", time.partial }
        });
        Mod::get()->setSavedValue("playtime", all);
    }

    // ---- Opening a level ----

    void openLevel(int id) {
        auto director = CCDirector::get();

        // RobTop's own demons (Clubstep, Deadlocked...) live on the main level screen
        if (id <= 22) {
            director->replaceScene(CCTransitionFade::create(.5f, LevelSelectLayer::scene(id - 1)));
            return;
        }

        CCScene* scene = nullptr;
        if (auto level = GameLevelManager::get()->getSavedLevel(id)) {
            scene = LevelInfoLayer::scene(level, false);
        }
        else {
            // Not saved in the game any more, so look it up online
            scene = LevelBrowserLayer::scene(GJSearchObject::create(SearchType::Search, std::to_string(id)));
        }
        director->pushScene(CCTransitionFade::create(.5f, scene));
    }

    // ---- The page for one demon ----

    class DemonPopup : public Popup {
    protected:
        static constexpr float WIDTH = 300.f;
        static constexpr float HEIGHT = 210.f;

        bool init(diary::Entry const& e, std::string const& dateFormat, Popup* diaryPopup) {
            if (!Popup::init(WIDTH, HEIGHT)) return false;
            this->setTitle(diary::shownName(e));
            m_title->setLimitLabelWidth(230.f, .7f, .1f);

            this->addText("by " + diary::shownCreator(e), "goldFont.fnt", .5f, { WIDTH / 2, HEIGHT - 40.f }, .5f, 230.f);

            if (auto face = GJDifficultySprite::create(e.face, GJDifficultyName::Long)) {
                auto size = face->getContentSize();
                face->setScale(62.f / std::max({ size.width, size.height, 1.f }));
                face->setPosition({ 62.f, 118.f });
                m_mainLayer->addChild(face);
            }

            auto time = diary::duration(e.seconds);
            if (e.partial && e.seconds >= 1) time += "+";
            this->addLine("Beaten", diary::date(e.date, dateFormat), 146.f);
            this->addLine("Attempts", diary::number(e.attempts), 127.f);
            this->addLine("Time", time, 108.f);
            this->addLine("Level ID", std::to_string(e.id), 89.f);

            auto sprite = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png");
            if (!sprite) return true;
            sprite->setScale(56.f / std::max(sprite->getContentHeight(), 1.f));
            auto play = Button::createWithNode(sprite, [this, diaryPopup, id = e.id](auto) {
                // Copied, because closing the windows deletes this button
                auto level = id;
                diaryPopup->onClose(nullptr);
                this->onClose(nullptr);
                openLevel(level);
            });
            play->setPosition({ WIDTH / 2, 42.f });
            m_mainLayer->addChild(play);
            return true;
        }

        CCLabelBMFont* addText(
            std::string const& text, char const* font, float scale,
            CCPoint position, float anchorX, float maxWidth
        ) {
            auto label = CCLabelBMFont::create(text.c_str(), font);
            label->setAnchorPoint({ anchorX, .5f });
            label->setPosition(position);
            label->limitLabelWidth(maxWidth, scale, .1f);
            m_mainLayer->addChild(label);
            return label;
        }

        void addLine(char const* name, std::string const& value, float y) {
            this->addText(name, "goldFont.fnt", .45f, { 115.f, y }, 0.f, 60.f);
            this->addText(value, "bigFont.fnt", .38f, { WIDTH - 20.f, y }, 1.f, 98.f);
        }

    public:
        static DemonPopup* create(diary::Entry const& e, std::string const& dateFormat, Popup* diaryPopup) {
            auto popup = new DemonPopup();
            if (popup->init(e, dateFormat, diaryPopup)) {
                popup->autorelease();
                return popup;
            }
            delete popup;
            return nullptr;
        }
    };

    // ---- The diary window ----

    class DiaryPopup : public Popup {
    protected:
        static constexpr float WIDTH = 420.f;
        static constexpr float HEIGHT = 280.f;
        static constexpr float LIST_WIDTH = 384.f;
        static constexpr float LIST_HEIGHT = 176.f;
        static constexpr float ROW_HEIGHT = 44.f;
        static constexpr size_t PER_PAGE = 20;

        std::vector<diary::Entry> m_entries;
        diary::Sort m_sort = diary::Sort::Newest;
        size_t m_page = 0;
        std::string m_dateFormat;
        ScrollLayer* m_list = nullptr;
        CCLabelBMFont* m_pageLabel = nullptr;
        ButtonSprite* m_sortSprite = nullptr;
        CCMenuItemSpriteExtra* m_prev = nullptr;
        CCMenuItemSpriteExtra* m_next = nullptr;
        // Cancelled automatically when the window closes
        async::TaskHolder<std::map<int, diary::Info>> m_lookUp;

        bool init() {
            if (!Popup::init(WIDTH, HEIGHT)) return false;
            this->setTitle("Demon Diary");
            m_dateFormat = Mod::get()->getSettingValue<std::string>("date-format");

            m_entries = loadWithOldDemons();
            if (!Mod::get()->getSettingValue<bool>("show-old")) {
                std::erase_if(m_entries, [](auto const& e) { return e.date == 0; });
            }

            int64_t attempts = 0;
            double seconds = 0;
            for (auto const& e : m_entries) {
                attempts += e.attempts;
                seconds += e.seconds;
            }
            auto text = fmt::format(
                "{} {}   {} attempts", diary::number(m_entries.size()),
                m_entries.size() == 1 ? "demon" : "demons", diary::number(attempts)
            );
            if (seconds >= 1) text += "   " + diary::duration(seconds);
            this->addText(m_mainLayer, text, "bigFont.fnt", .35f, { WIDTH / 2, HEIGHT - 42.f }, .5f, 380.f);

            auto left = (WIDTH - LIST_WIDTH) / 2;
            auto bottom = 46.f;
            auto background = CCLayerColor::create({ 0, 0, 0, 90 }, LIST_WIDTH, LIST_HEIGHT);
            background->setPosition({ left, bottom });
            m_mainLayer->addChild(background);

            m_list = ScrollLayer::create(CCSize { LIST_WIDTH, LIST_HEIGHT });
            // Geode places scroll lists by their center unless told otherwise
            m_list->setAnchorPoint({ 0.f, 0.f });
            m_list->setPosition({ left, bottom });
            m_mainLayer->addChild(m_list);

            m_sortSprite = ButtonSprite::create("Newest", 90, true, "bigFont.fnt", "GJ_button_04.png", 26.f, .5f);
            auto sortButton = CCMenuItemSpriteExtra::create(
                m_sortSprite, this, menu_selector(DiaryPopup::onSort)
            );
            sortButton->setPosition({ left + 52.f, 24.f });
            m_buttonMenu->addChild(sortButton);

            m_pageLabel = this->addText(m_mainLayer, "", "goldFont.fnt", .45f, { WIDTH - left - 55.f, 24.f }, .5f, 60.f);
            m_prev = this->addArrow({ WIDTH - left - 100.f, 24.f }, false);
            m_next = this->addArrow({ WIDTH - left - 10.f, 24.f }, true);

            this->showPage();
            this->findMissingNames();
            return true;
        }

        void findMissingNames() {
            std::vector<int> ids;
            for (auto const& e : m_entries) {
                if (diary::needsInfo(e)) ids.push_back(e.id);
            }
            if (ids.empty()) return;

            m_lookUp.spawn(lookUp(std::move(ids)), [this](std::map<int, diary::Info> found) {
                auto saved = loadDiary();
                if (diary::fillMissing(saved, found)) saveDiary(saved);
                if (diary::fillMissing(m_entries, found)) this->showPage();
            });
        }

        CCLabelBMFont* addText(
            CCNode* parent, std::string const& text, char const* font,
            float scale, CCPoint position, float anchorX, float maxWidth
        ) {
            auto label = CCLabelBMFont::create(text.c_str(), font);
            label->setAnchorPoint({ anchorX, .5f });
            label->setPosition(position);
            label->limitLabelWidth(maxWidth, scale, .1f);
            parent->addChild(label);
            return label;
        }

        CCMenuItemSpriteExtra* addArrow(CCPoint position, bool next) {
            auto sprite = CCSprite::createWithSpriteFrameName("GJ_arrow_03_001.png");
            sprite->setFlipX(next);
            sprite->setScale(.55f);
            auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(DiaryPopup::onPage));
            button->setTag(next ? 1 : -1);
            button->setPosition(position);
            m_buttonMenu->addChild(button);
            return button;
        }

        void showPage() {
            diary::sort(m_entries, m_sort);
            m_list->m_contentLayer->removeAllChildren();

            auto pages = std::max<size_t>(1, (m_entries.size() + PER_PAGE - 1) / PER_PAGE);
            m_page = std::min(m_page, pages - 1);
            auto first = m_page * PER_PAGE;
            auto count = std::min(PER_PAGE, m_entries.size() - first);

            auto height = std::max(LIST_HEIGHT, count * ROW_HEIGHT);
            m_list->m_contentLayer->setContentSize({ LIST_WIDTH, height });
            for (size_t i = 0; i < count; i++) {
                auto row = this->createRow(m_entries[first + i], i % 2 == 0);
                row->setPosition({ 0.f, height - (i + 1) * ROW_HEIGHT });
                m_list->m_contentLayer->addChild(row);
            }
            if (m_entries.empty()) {
                this->addText(
                    m_list->m_contentLayer, "No demons yet. Go beat one!", "bigFont.fnt",
                    .5f, { LIST_WIDTH / 2, height / 2 }, .5f, 340.f
                );
            }
            m_list->scrollToTop();

            m_pageLabel->setString(fmt::format("{} / {}", m_page + 1, pages).c_str());
            m_pageLabel->limitLabelWidth(60.f, .45f, .1f);
            m_prev->setVisible(m_page > 0);
            m_next->setVisible(m_page + 1 < pages);
        }

        CCNode* createRow(diary::Entry const& e, bool light) {
            auto row = CCNode::create();
            row->setContentSize({ LIST_WIDTH, ROW_HEIGHT });
            if (light) row->addChild(CCLayerColor::create({ 255, 255, 255, 18 }, LIST_WIDTH, ROW_HEIGHT));

            if (auto face = GJDifficultySprite::create(e.face, GJDifficultyName::Short)) {
                auto size = face->getContentSize();
                face->setScale(34.f / std::max({ size.width, size.height, 1.f }));
                face->setPosition({ 24.f, ROW_HEIGHT / 2 });
                row->addChild(face);
            }

            this->addText(row, diary::shownName(e), "bigFont.fnt", .45f, { 48.f, 29.f }, 0.f, 170.f);
            this->addText(row, "by " + diary::shownCreator(e), "goldFont.fnt", .42f, { 48.f, 12.f }, 0.f, 170.f);

            auto time = diary::duration(e.seconds);
            if (e.partial && e.seconds >= 1) time += "+";
            auto right = LIST_WIDTH - 46.f;
            auto date = this->addText(row, diary::date(e.date, m_dateFormat), "bigFont.fnt", .35f, { right, 34.f }, 1.f, 118.f);
            if (e.date == 0) date->setOpacity(130);
            this->addText(row, diary::number(e.attempts) + (e.attempts == 1 ? " attempt" : " attempts"), "bigFont.fnt", .3f, { right, 21.f }, 1.f, 118.f)
                ->setColor({ 255, 210, 90 });
            this->addText(row, "Time: " + time, "bigFont.fnt", .3f, { right, 9.f }, 1.f, 118.f)
                ->setColor({ 130, 225, 255 });

            if (auto sprite = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png")) {
                sprite->setScale(28.f / std::max(sprite->getContentHeight(), 1.f));
                auto open = Button::createWithNode(sprite, [this, e](auto) {
                    if (auto popup = DemonPopup::create(e, m_dateFormat, this)) popup->show();
                });
                // Lets you still scroll when you start dragging on the button
                open->setSwallowTouches(false);
                open->setDragCancelDistance(8.f);
                open->setPosition({ LIST_WIDTH - 23.f, ROW_HEIGHT / 2 });
                row->addChild(open);
            }
            return row;
        }

        void onSort(CCObject*) {
            constexpr std::array names { "Newest", "Hardest", "Attempts", "Time" };
            auto next = (static_cast<size_t>(m_sort) + 1) % names.size();
            m_sort = static_cast<diary::Sort>(next);
            m_sortSprite->setString(names[next]);
            m_page = 0;
            this->showPage();
        }

        void onPage(CCObject* sender) {
            if (sender->getTag() > 0) m_page++;
            else if (m_page > 0) m_page--;
            this->showPage();
        }

    public:
        static DiaryPopup* create() {
            auto popup = new DiaryPopup();
            if (popup->init()) {
                popup->autorelease();
                return popup;
            }
            delete popup;
            return nullptr;
        }
    };
}

class $modify(DiaryPlayLayer, PlayLayer) {
    struct Fields {
        bool tracking = false;
        bool won = false;
        int attemptsBefore = 0;
        PlayTime time;
        double savedAt = 0;
        std::chrono::steady_clock::time_point lastFrame {};
    };

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        // Read first, the game may count the first attempt while loading
        auto attempts = level ? level->m_attempts.value() : 0;
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        if (isDemon(level)) {
            auto fields = m_fields.self();
            fields->tracking = true;
            fields->attemptsBefore = attempts;
            fields->time = loadTime(level->m_levelID.value()).value_or(PlayTime { 0, attempts > 0 });
        }
        return true;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        auto fields = m_fields.self();
        if (!fields->tracking || fields->won) return;

        // Real time, so speedhacks don't change it. Long gaps are pauses.
        auto now = std::chrono::steady_clock::now();
        auto passed = std::chrono::duration<double>(now - fields->lastFrame).count();
        fields->lastFrame = now;
        if (passed < .5) fields->time.seconds += passed;

        // Keep a copy in case the game is closed in the middle of the level
        if (fields->time.seconds - fields->savedAt >= 30) {
            fields->savedAt = fields->time.seconds;
            saveTime(m_level->m_levelID.value(), fields->time);
        }
    }

    void levelComplete() {
        auto fields = m_fields.self();
        bool counts = fields->tracking && !fields->won && !m_isPracticeMode && !m_isTestMode;

        // Before the game marks this level as beaten, so older wins keep "no date"
        std::vector<diary::Entry> list;
        if (counts) {
            list = loadWithOldDemons();
            counts = !hasLevel(list, m_level->m_levelID.value());
        }

        PlayLayer::levelComplete();
        if (!counts) return;

        fields->won = true;
        auto entry = makeEntry(m_level);
        entry.attempts = diary::totalAttempts(fields->attemptsBefore, m_level->m_attempts.value(), m_attempts);
        entry.date = static_cast<int64_t>(std::time(nullptr));
        entry.seconds = fields->time.seconds;
        entry.partial = fields->time.partial;
        list.push_back(entry);
        saveTime(entry.id, fields->time);
        saveDiary(list);

        if (Mod::get()->getSettingValue<bool>("notify")) {
            Notification::create(entry.name + " added to Demon Diary!", NotificationIcon::Success, 3.f)->show();
        }
    }

    void onQuit() {
        auto fields = m_fields.self();
        if (fields->tracking) saveTime(m_level->m_levelID.value(), fields->time);
        PlayLayer::onQuit();
    }
};

class $modify(DiaryMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;

        auto menu = this->getChildByID("bottom-menu");
        auto icon = CCSprite::create("diary-icon.png"_spr);
        if (!menu || !icon) return true;

        auto button = CCMenuItemSpriteExtra::create(
            CircleButtonSprite::create(icon, CircleBaseColor::Green, CircleBaseSize::MediumAlt),
            this, menu_selector(DiaryMenuLayer::onDiary)
        );
        button->setID("diary-button"_spr);
        menu->addChild(button);
        menu->updateLayout();
        return true;
    }

    void onDiary(CCObject*) {
        if (auto popup = DiaryPopup::create()) popup->show();
    }
};
