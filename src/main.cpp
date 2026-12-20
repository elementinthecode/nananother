#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/cocos.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

namespace nanov {
	// ---------- frame extraction ----------

	// 0 = running, 1 = done, 2 = failed
	struct ExtractState {
		std::atomic<int> status{ 0 };
	};

	std::unordered_map<std::string, std::shared_ptr<ExtractState>> g_jobs;

	std::string frameFile(std::string const& dir, int n) {
		return fmt::format("{}/{:06d}.jpg", dir, n);
	}

	bool fileExists(std::string const& p) {
		std::error_code ec;
		return std::filesystem::exists(std::filesystem::path(p), ec);
	}

	int runFfmpeg(std::string const& video, std::string const& dir) {
#ifdef GEODE_IS_WINDOWS
		std::string cmd = fmt::format(
			"ffmpeg -y -i \"{}\" -vf scale=960:-2 -fps_mode passthrough -q:v 5 \"{}/%06d.jpg\"",
			video, dir
		);
		STARTUPINFOA si{};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi{};
		if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
			return -1;
		}
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		return static_cast<int>(code);
#else
		return -1;
#endif
	}

	std::string cacheKeyFor(std::string const& video) {
		std::error_code ec;
		auto size = std::filesystem::file_size(std::filesystem::path(video), ec);
		return fmt::format("{:x}", std::hash<std::string>{}(video + std::to_string(size)));
	}

	// ---------- small string helpers ----------

	std::string baseName(std::string const& path) {
		auto slash = path.find_last_of("/\\");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	std::string shorten(std::string const& s, size_t n) {
		return s.size() <= n ? s : s.substr(0, n - 1) + ".";
	}

	std::vector<std::string> splitLines(std::string const& s) {
		std::vector<std::string> out;
		size_t start = 0;
		while (start <= s.size()) {
			auto end = s.find('\n', start);
			if (end == std::string::npos) end = s.size();
			out.push_back(s.substr(start, end - start));
			start = end + 1;
		}
		return out;
	}

	// ---------- per-level video storage ----------

	struct VideoEntry {
		std::string lvKey;
		std::string levelName;
		std::string cacheKey;
		std::string video;
		int start = 0;
	};

	std::optional<VideoEntry> loadEntry(std::string const& lvKey) {
		auto raw = Mod::get()->getSavedValue<std::string>("lv-" + lvKey, std::string());
		if (raw.empty()) return std::nullopt;
		auto lines = splitLines(raw);
		if (lines.size() < 3) return std::nullopt;
		int start = lines.size() > 3 ? std::atoi(lines[3].c_str()) : 0;
		return VideoEntry{ lvKey, lines[2], lines[0], lines[1], start };
	}

	void saveEntry(VideoEntry const& e) {
		auto mod = Mod::get();
		mod->setSavedValue<std::string>("lv-" + e.lvKey, e.cacheKey + "\n" + e.video + "\n" + e.levelName + "\n" + std::to_string(e.start));

		auto index = mod->getSavedValue<std::string>("lv-index", std::string());
		auto keys = splitLines(index);
		if (std::find(keys.begin(), keys.end(), e.lvKey) == keys.end()) {
			index += (index.empty() ? "" : "\n") + e.lvKey;
			mod->setSavedValue<std::string>("lv-index", index);
		}
	}

	// newest first, excluding one level
	std::vector<VideoEntry> allEntries(std::string const& exclude) {
		std::vector<VideoEntry> out;
		auto keys = splitLines(Mod::get()->getSavedValue<std::string>("lv-index", std::string()));
		for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
			if (it->empty() || *it == exclude) continue;
			if (auto e = loadEntry(*it)) out.push_back(*e);
		}
		return out;
	}

	bool currentLevel(std::string& lvKey, std::string& name) {
		auto pl = PlayLayer::get();
		if (!pl || !pl->m_level) return false;
		auto level = pl->m_level;
		int id = level->m_levelID.value();
		name = std::string(level->m_levelName);
		lvKey = id != 0 ? std::to_string(id) : "local-" + name;
		return true;
	}
}

using namespace nanov;

void openViewer(VideoEntry const& e);
void openSourcePopup(std::string const& lvKey, std::string const& lvName);

// ======================= frame viewer =======================

class FrameViewer : public geode::Popup {
protected:
	static constexpr float kFrameW = 380.f;
	static constexpr float kFrameH = 214.f;
	static constexpr float kBarW = 330.f;

	VideoEntry m_entry;
	std::string m_dir;
	std::shared_ptr<ExtractState> m_job;
	int m_count = 0;
	int m_cur = 0;
	int m_probe = 0;
	bool m_ready = false;
	bool m_playing = false;
	float m_accum = 0.f;
	float m_poll = 1.f;
	float m_zoom = 1.f;
	int m_start = 0;
	float m_cx = 0.5f;
	float m_cy = 0.5f;
	float m_texW = 1.f;
	float m_texH = 1.f;
	bool m_dragging = false;
	CCPoint m_lastMouse = { 0.f, 0.f };
	CCMenuItemSpriteExtra* m_frameBtn = nullptr;
	std::string m_lastPath;
	CCSprite* m_frame = nullptr;
	CCLabelBMFont* m_status = nullptr;
	CCLabelBMFont* m_percent = nullptr;
	CCLabelBMFont* m_zoomLabel = nullptr;
	CCLayerColor* m_fill = nullptr;
	CCLayerColor* m_thumb = nullptr;
	CCMenuItemSpriteExtra* m_bar = nullptr;
	TextInput* m_input = nullptr;
	ButtonSprite* m_playSpr = nullptr;

	CCMenuItemSpriteExtra* addBtn(char const* text, int tag, CCPoint pos, SEL_MenuHandler cb, float scale = 0.5f) {
		auto spr = ButtonSprite::create(text);
		spr->setScale(scale);
		auto btn = CCMenuItemSpriteExtra::create(spr, this, cb);
		btn->setTag(tag);
		m_buttonMenu->addChildAtPosition(btn, Anchor::Center, pos);
		return btn;
	}

	bool init(VideoEntry const& entry) {
		if (!Popup::init(500.f, 310.f)) return false;
		m_entry = entry;
		m_start = entry.start;
		this->setMouseEnabled(true);

		// invisible area over the frame: drag to pan when zoomed
		auto dragArea = CCLayerColor::create({ 0, 0, 0, 0 }, kFrameW, kFrameH);
		m_frameBtn = CCMenuItemSpriteExtra::create(dragArea, this, menu_selector(FrameViewer::onFrame));
		m_frameBtn->setScaleMultiplier(1.f);
		m_buttonMenu->addChildAtPosition(m_frameBtn, Anchor::Center, { 0.f, 35.f });

		m_status = CCLabelBMFont::create("", "bigFont.fnt");
		m_status->setScale(0.45f);
		m_mainLayer->addChildAtPosition(m_status, Anchor::Center, { 0.f, 35.f });

		// progress bar (click or drag to seek)
		auto barNode = CCNode::create();
		barNode->setContentSize({ kBarW, 20.f });
		auto track = CCLayerColor::create({ 40, 40, 40, 255 }, kBarW, 8.f);
		track->setPosition({ 0.f, 6.f });
		barNode->addChild(track);
		m_fill = CCLayerColor::create({ 80, 200, 120, 255 }, 1.f, 8.f);
		m_fill->setPosition({ 0.f, 6.f });
		barNode->addChild(m_fill);
		m_thumb = CCLayerColor::create({ 255, 255, 255, 255 }, 6.f, 20.f);
		m_thumb->setPosition({ -3.f, 0.f });
		barNode->addChild(m_thumb);

		m_bar = CCMenuItemSpriteExtra::create(barNode, this, menu_selector(FrameViewer::onBar));
		m_bar->setScaleMultiplier(1.f);
		m_buttonMenu->addChildAtPosition(m_bar, Anchor::Center, { -25.f, -88.f });

		m_percent = CCLabelBMFont::create("0.0%", "bigFont.fnt");
		m_percent->setScale(0.4f);
		m_mainLayer->addChildAtPosition(m_percent, Anchor::Center, { 195.f, -88.f });

		// step + play
		addBtn("-10", -10, { -150.f, -113.f }, menu_selector(FrameViewer::onStep));
		addBtn("<", -1, { -100.f, -113.f }, menu_selector(FrameViewer::onStep));
		addBtn(">", 1, { 0.f, -113.f }, menu_selector(FrameViewer::onStep));
		addBtn("+10", 10, { 50.f, -113.f }, menu_selector(FrameViewer::onStep));

		m_playSpr = ButtonSprite::create("Play");
		m_playSpr->setScale(0.5f);
		auto playBtn = CCMenuItemSpriteExtra::create(m_playSpr, this, menu_selector(FrameViewer::onPlay));
		m_buttonMenu->addChildAtPosition(playBtn, Anchor::Center, { -50.f, -113.f });

		// zoom
		addBtn("-", -1, { 110.f, -113.f }, menu_selector(FrameViewer::onZoom));
		m_zoomLabel = CCLabelBMFont::create("x1", "bigFont.fnt");
		m_zoomLabel->setScale(0.4f);
		m_mainLayer->addChildAtPosition(m_zoomLabel, Anchor::Center, { 155.f, -113.f });
		addBtn("+", 1, { 200.f, -113.f }, menu_selector(FrameViewer::onZoom));

		// go to percent
		m_input = TextInput::create(80.f, "%", "bigFont.fnt");
		m_input->setFilter("0123456789.");
		m_input->setMaxCharCount(5);
		m_mainLayer->addChildAtPosition(m_input, Anchor::Center, { -70.f, -139.f });
		addBtn("Go", 0, { -5.f, -139.f }, menu_selector(FrameViewer::onGo));

		// intro offset
		addBtn("Set start", 0, { 48.f, -139.f }, menu_selector(FrameViewer::onSetStart), 0.45f);
		addBtn("Clear start", 0, { 120.f, -139.f }, menu_selector(FrameViewer::onClearStart), 0.45f);

		// change video
		addBtn("Change", 0, { 218.f, 133.f }, menu_selector(FrameViewer::onChange), 0.4f);

		// frame cache for this video (shared between levels that use the same video)
		m_dir = fmt::format("{}/frames/{}", std::string(Mod::get()->getSaveDir().string()), m_entry.cacheKey);
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(m_dir), ec);

		if (fileExists(m_dir + "/done.txt")) {
			m_job = std::make_shared<ExtractState>();
			m_job->status = 1;
		} else {
			auto it = g_jobs.find(m_entry.cacheKey);
			if (it != g_jobs.end() && it->second->status == 0) {
				m_job = it->second;
			} else {
				m_job = std::make_shared<ExtractState>();
				g_jobs[m_entry.cacheKey] = m_job;
				std::thread([job = m_job, video = m_entry.video, dir = m_dir]() {
					int code = runFfmpeg(video, dir);
					if (code == 0) {
						std::ofstream(dir + "/done.txt") << "ok";
						job->status = 1;
					} else {
						job->status = 2;
					}
				}).detach();
			}
		}

		this->scheduleUpdate();
		return true;
	}

	void applyView() {
		if (!m_frame) return;
		float rw = m_texW / m_zoom;
		float rh = m_texH / m_zoom;
		float x0 = std::clamp(m_cx * m_texW - rw / 2.f, 0.f, m_texW - rw);
		float y0 = std::clamp(m_cy * m_texH - rh / 2.f, 0.f, m_texH - rh);
		m_cx = (x0 + rw / 2.f) / m_texW;
		m_cy = (y0 + rh / 2.f) / m_texH;
		m_frame->setTextureRect(CCRect(x0, y0, rw, rh));
		m_frame->setScale(std::min(kFrameW / rw, kFrameH / rh));
	}

	void showFrame(int i) {
		if (m_count <= 0) return;
		m_cur = std::clamp(i, m_start, m_count - 1);

		auto path = frameFile(m_dir, m_cur + 1);
		auto sprite = CCSprite::create(path.c_str());
		if (!sprite) return;

		if (m_frame) m_frame->removeFromParent();
		if (!m_lastPath.empty() && m_lastPath != path) {
			CCTextureCache::sharedTextureCache()->removeTextureForKey(m_lastPath.c_str());
		}
		m_lastPath = path;

		auto sz = sprite->getContentSize();
		m_texW = sz.width;
		m_texH = sz.height;
		m_mainLayer->addChildAtPosition(sprite, Anchor::Center, { 0.f, 35.f });
		m_frame = sprite;
		applyView();

		int span = m_count - 1 - m_start;
		float p = span > 0 ? static_cast<float>(m_cur - m_start) / static_cast<float>(span) : 0.f;
		m_fill->setContentSize({ std::max(1.f, kBarW * p), 8.f });
		m_thumb->setPositionX(kBarW * p - 3.f);
		m_percent->setString(fmt::format("{:.1f}%", p * 100.f).c_str());
	}

	void zoomBy(float delta, bool atCursor) {
		if (!m_ready) return;
		float newZoom = std::clamp(m_zoom + delta, 1.f, 5.f);
		if (newZoom == m_zoom) return;

		// keep the point under the cursor fixed while zooming
		float u = 0.f, v = 0.f;
		if (atCursor) {
			auto local = m_frameBtn->convertToNodeSpace(geode::cocos::getMousePos());
			if (local.x >= 0.f && local.x <= kFrameW && local.y >= 0.f && local.y <= kFrameH) {
				u = local.x / kFrameW - 0.5f;
				v = local.y / kFrameH - 0.5f;
			}
		}
		float rwOld = m_texW / m_zoom, rhOld = m_texH / m_zoom;
		float rwNew = m_texW / newZoom, rhNew = m_texH / newZoom;
		float px = m_cx * m_texW + u * rwOld;
		float py = m_cy * m_texH - v * rhOld;
		m_cx = (px - u * rwNew) / m_texW;
		m_cy = (py + v * rhNew) / m_texH;

		m_zoom = newZoom;
		m_zoomLabel->setString(fmt::format("x{:g}", m_zoom).c_str());
		applyView();
	}

	void stopPlaying() {
		m_playing = false;
		m_playSpr->setString("Play");
	}

	void onBar(CCObject*) {}
	void onFrame(CCObject*) {}

	void scrollWheel(float y, float) override {
		if (y == 0.f) return;
		zoomBy(y < 0.f ? 0.25f : -0.25f, true);
	}

	void onStep(CCObject* sender) {
		if (!m_ready) return;
		stopPlaying();
		showFrame(m_cur + static_cast<CCNode*>(sender)->getTag());
	}

	void onPlay(CCObject*) {
		if (!m_ready) return;
		if (m_cur >= m_count - 1) showFrame(m_start);
		m_playing = !m_playing;
		m_playSpr->setString(m_playing ? "Pause" : "Play");
	}

	void onZoom(CCObject* sender) {
		zoomBy(0.5f * static_cast<float>(static_cast<CCNode*>(sender)->getTag()), false);
	}

	void onGo(CCObject*) {
		if (!m_ready) return;
		auto text = std::string(m_input->getString());
		if (text.empty()) return;
		double pct = std::clamp(std::strtod(text.c_str(), nullptr), 0.0, 100.0);
		stopPlaying();
		showFrame(m_start + static_cast<int>(std::round(pct / 100.0 * (m_count - 1 - m_start))));
	}

	void onSetStart(CCObject*) {
		if (!m_ready) return;
		m_start = m_cur;
		m_entry.start = m_start;
		saveEntry(m_entry);
		showFrame(m_cur);
	}

	void onClearStart(CCObject*) {
		if (!m_ready) return;
		m_start = 0;
		m_entry.start = 0;
		saveEntry(m_entry);
		showFrame(m_cur);
	}

	void onChange(CCObject*) {
		auto lvKey = m_entry.lvKey;
		auto lvName = m_entry.levelName;
		this->onClose(nullptr);
		openSourcePopup(lvKey, lvName);
	}

	void update(float dt) override {
		if (!m_ready) {
			if (!m_job) return;
			m_poll += dt;
			if (m_poll < 0.3f) return;
			m_poll = 0.f;

			while (fileExists(frameFile(m_dir, m_probe + 1))) m_probe++;

			int status = m_job->status;
			if (status == 1) {
				m_count = m_probe;
				if (m_count <= 0) {
					m_status->setString("No frames found.");
					m_job = nullptr;
					return;
				}
				m_ready = true;
				m_status->setString("");
				m_start = std::clamp(m_start, 0, m_count - 1);
				showFrame(m_start);
			} else if (status == 2) {
				m_status->setString("ffmpeg failed. Install it with: winget install ffmpeg");
				m_job = nullptr;
			} else {
				m_status->setString(fmt::format("Extracting frames... {}", m_probe).c_str());
			}
			return;
		}

		// dragging the bar
		if (m_bar->isSelected()) {
			stopPlaying();
			auto local = m_bar->convertToNodeSpace(geode::cocos::getMousePos());
			float v = std::clamp(local.x / kBarW, 0.f, 1.f);
			int f = m_start + static_cast<int>(std::round(v * static_cast<float>(m_count - 1 - m_start)));
			if (f != m_cur) showFrame(f);
			return;
		}

		// dragging the frame (pan)
		if (m_frameBtn->isSelected() && m_zoom > 1.f) {
			auto mouse = geode::cocos::getMousePos();
			if (m_dragging) {
				float s = kFrameW / (m_texW / m_zoom);
				m_cx -= (mouse.x - m_lastMouse.x) / s / m_texW;
				m_cy += (mouse.y - m_lastMouse.y) / s / m_texH;
				applyView();
			}
			m_lastMouse = mouse;
			m_dragging = true;
		} else {
			m_dragging = false;
		}

		if (m_playing) {
			m_accum += dt;
			int steps = static_cast<int>(m_accum * 60.f);
			if (steps > 0) {
				m_accum -= static_cast<float>(steps) / 60.f;
				showFrame(m_cur + steps);
				if (m_cur >= m_count - 1) stopPlaying();
			}
		}
	}

public:
	static FrameViewer* create(VideoEntry const& entry) {
		auto ret = new FrameViewer();
		if (ret->init(entry)) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}
};

// ======================= pick a video source =======================

class ExistingPopup : public geode::Popup {
protected:
	std::string m_lvKey;
	std::string m_lvName;
	std::vector<VideoEntry> m_entries;

	bool init(std::string const& lvKey, std::string const& lvName) {
		m_lvKey = lvKey;
		m_lvName = lvName;
		m_entries = allEntries(lvKey);
		if (m_entries.size() > 6) m_entries.resize(6);

		int n = static_cast<int>(m_entries.size());
		float height = 60.f + 32.f * static_cast<float>(n);
		if (!Popup::init(380.f, height)) return false;

		float half = height / 2.f;
		auto title = CCLabelBMFont::create("Use the video from...", "bigFont.fnt");
		title->setScale(0.5f);
		m_mainLayer->addChildAtPosition(title, Anchor::Center, { 0.f, half - 20.f });

		for (int i = 0; i < n; i++) {
			auto caption = shorten(m_entries[i].levelName, 14) + " - " + shorten(baseName(m_entries[i].video), 16);
			auto spr = ButtonSprite::create(caption.c_str());
			spr->setScale(0.55f);
			auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(ExistingPopup::onPick));
			btn->setTag(i);
			m_buttonMenu->addChildAtPosition(btn, Anchor::Center, { 0.f, half - 50.f - 32.f * static_cast<float>(i) });
		}
		return true;
	}

	void onPick(CCObject* sender) {
		int idx = static_cast<CCNode*>(sender)->getTag();
		if (idx < 0 || idx >= static_cast<int>(m_entries.size())) return;
		auto chosen = m_entries[idx];
		chosen.lvKey = m_lvKey;
		chosen.levelName = m_lvName;
		this->onClose(nullptr);
		openViewer(chosen);
	}

public:
	static ExistingPopup* create(std::string const& lvKey, std::string const& lvName) {
		auto ret = new ExistingPopup();
		if (ret->init(lvKey, lvName)) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}
};

class SourcePopup : public geode::Popup {
protected:
	std::string m_lvKey;
	std::string m_lvName;

	bool init(std::string const& lvKey, std::string const& lvName) {
		if (!Popup::init(320.f, 170.f)) return false;
		m_lvKey = lvKey;
		m_lvName = lvName;

		auto title = CCLabelBMFont::create("Video for this level", "bigFont.fnt");
		title->setScale(0.5f);
		m_mainLayer->addChildAtPosition(title, Anchor::Center, { 0.f, 58.f });

		auto fileSpr = ButtonSprite::create("Open file");
		fileSpr->setScale(0.8f);
		auto fileBtn = CCMenuItemSpriteExtra::create(fileSpr, this, menu_selector(SourcePopup::onFile));
		m_buttonMenu->addChildAtPosition(fileBtn, Anchor::Center, { 0.f, 12.f });

		if (allEntries(lvKey).empty()) {
			auto none = CCLabelBMFont::create("No other level has a video yet", "bigFont.fnt");
			none->setScale(0.33f);
			m_mainLayer->addChildAtPosition(none, Anchor::Center, { 0.f, -38.f });
		} else {
			auto exSpr = ButtonSprite::create("From existing level");
			exSpr->setScale(0.8f);
			auto exBtn = CCMenuItemSpriteExtra::create(exSpr, this, menu_selector(SourcePopup::onExisting));
			m_buttonMenu->addChildAtPosition(exBtn, Anchor::Center, { 0.f, -38.f });
		}
		return true;
	}

	void onFile(CCObject*) {
		auto lvKey = m_lvKey;
		auto lvName = m_lvName;
		this->onClose(nullptr);
		async::spawn(
			file::pick(file::PickMode::OpenFile, {}),
			[lvKey, lvName](Result<std::optional<asp::fs::Path>> result) {
				if (!result.isOk()) return;
				auto picked = result.unwrap();
				if (!picked) return;
				std::string video(picked->string());
				openViewer(VideoEntry{ lvKey, lvName, cacheKeyFor(video), video });
			}
		);
	}

	void onExisting(CCObject*) {
		auto lvKey = m_lvKey;
		auto lvName = m_lvName;
		this->onClose(nullptr);
		if (auto popup = ExistingPopup::create(lvKey, lvName)) popup->show();
	}

public:
	static SourcePopup* create(std::string const& lvKey, std::string const& lvName) {
		auto ret = new SourcePopup();
		if (ret->init(lvKey, lvName)) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}
};

void openViewer(VideoEntry const& e) {
	saveEntry(e);
	if (auto viewer = FrameViewer::create(e)) viewer->show();
}

void openSourcePopup(std::string const& lvKey, std::string const& lvName) {
	if (auto popup = SourcePopup::create(lvKey, lvName)) popup->show();
}

// ======================= pause menu button =======================

class $modify(NaNPauseLayer, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();

		auto spr = ButtonSprite::create("NaN");
		auto btn = CCMenuItemSpriteExtra::create(
			spr, this, menu_selector(NaNPauseLayer::onNaN)
		);

		auto menu = CCMenu::create();
		menu->addChild(btn);

		auto winSize = CCDirector::get()->getWinSize();
		menu->setPosition({ winSize.width - 50.f, 40.f });
		this->addChild(menu);
	}

	void onNaN(CCObject*) {
		std::string lvKey, lvName;
		if (!currentLevel(lvKey, lvName)) return;

		if (auto entry = loadEntry(lvKey)) {
			entry->levelName = lvName;
			openViewer(*entry);
		} else {
			openSourcePopup(lvKey, lvName);
		}
	}
};
