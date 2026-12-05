#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>

#include <cmath>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// Очередь шипов. PlayerObject::update вызывается внутри физики, а менять
// список объектов прямо там небезопасно, поэтому шипы только складываются
// в очередь, а создаются уже в LevelEditorLayer::update после оригинала.
// ---------------------------------------------------------------------------
struct SpikeRequest {
	CCPoint pos;
	float rot;
};

static std::vector<SpikeRequest> g_queue;
static int g_session = 0;       // растёт при каждом старте плейтеста
static bool g_wasPlaying = false;

static float edgeX(CCRect const& r, float s) { return s > 0.f ? r.getMaxX() : r.getMinX(); }
static float edgeY(CCRect const& r, float s) { return s > 0.f ? r.getMaxY() : r.getMinY(); }

static void pushSpike(CCPoint notch, CCPoint out, float off) {
	float len = std::sqrt(out.x * out.x + out.y * out.y);
	if (len < 1e-6f) return;
	out = ccp(out.x / len, out.y / len);

	// Шип по умолчанию смотрит вверх (0°), поворот идёт по часовой стрелке
	float rot = std::atan2(out.x, out.y) * 180.f / static_cast<float>(M_PI);
	if (rot < 0.f) rot += 360.f;

	if (g_queue.size() < 20000) {
		g_queue.push_back({ ccp(notch.x + out.x * off, notch.y + out.y * off), rot });
	}
}

// P — хитбокс на прошлом кадре, C — на текущем.
// Ищем «ступеньки» границы следа: точки, где грани двух соседних хитбоксов
// пересекаются, по одной с каждой стороны от траектории.
static void queueTrailSpikes(CCRect const& P, CCRect const& C, float off) {
	CCPoint pc = ccp(P.getMidX(), P.getMidY());
	CCPoint cc = ccp(C.getMidX(), C.getMidY());
	float dx = cc.x - pc.x;
	float dy = cc.y - pc.y;
	const float eps = 1e-3f;

	if (std::fabs(dx) < eps && std::fabs(dy) < eps) return;

	// Прямое вертикальное движение: ступенек нет, шипы справа и слева
	if (std::fabs(dx) < eps) {
		pushSpike(ccp(C.getMinX(), cc.y), ccp(-1.f, 0.f), off);
		pushSpike(ccp(C.getMaxX(), cc.y), ccp(1.f, 0.f), off);
		return;
	}
	// Прямое горизонтальное движение: края следа — сверху и снизу
	if (std::fabs(dy) < eps) {
		pushSpike(ccp(cc.x, C.getMaxY()), ccp(0.f, 1.f), off);
		pushSpike(ccp(cc.x, C.getMinY()), ccp(0.f, -1.f), off);
		return;
	}

	float sx = dx > 0.f ? 1.f : -1.f;
	float sy = dy > 0.f ? 1.f : -1.f;

	CCPoint mid = ccp((pc.x + cc.x) * 0.5f, (pc.y + cc.y) * 0.5f);
	CCPoint n = ccp(dy, -dx); // нормаль к направлению движения

	// Две ступеньки — на противоположных сторонах следа
	CCPoint notches[2] = {
		ccp(edgeX(P, sx), edgeY(C, -sy)),
		ccp(edgeX(C, -sx), edgeY(P, sy)),
	};

	for (auto& np : notches) {
		float d = (np.x - mid.x) * n.x + (np.y - mid.y) * n.y;
		CCPoint out = d >= 0.f ? n : ccp(-n.x, -n.y); // шип смотрит наружу
		pushSpike(np, out, off);
	}
}

// ---------------------------------------------------------------------------
// Хук игрока: на каждом физическом шаге запоминаем хитбокс и сравниваем
// его с предыдущим.
// ---------------------------------------------------------------------------
class $modify(SpikeTrailPlayer, PlayerObject) {
	struct Fields {
		bool m_hasPrev = false;
		CCRect m_prev;
		int m_frame = 0;
		int m_session = -1;
	};

	void update(float dt) {
		PlayerObject::update(dt);

		auto lel = GameManager::get()->m_levelEditorLayer;
		if (!lel || lel->m_playbackMode != PlaybackMode::Playing) return;
		if (this != lel->m_player1 && this != lel->m_player2) return;

		auto mod = Mod::get();
		auto f = m_fields.self();

		if (f->m_session != g_session) {
			f->m_session = g_session;
			f->m_hasPrev = false;
			f->m_frame = 0;
		}

		if (!mod->getSettingValue<bool>("enabled")) {
			f->m_hasPrev = false;
			return;
		}

		if (this == lel->m_player2 &&
			(!mod->getSettingValue<bool>("include-player2") || !this->isVisible())) {
			f->m_hasPrev = false;
			return;
		}

		int interval = std::max<int>(1, static_cast<int>(mod->getSettingValue<int64_t>("frame-interval")));
		if (++f->m_frame % interval != 0) return;

		CCRect cur = this->getObjectRect();

		if (f->m_hasPrev) {
			float jx = cur.getMidX() - f->m_prev.getMidX();
			float jy = cur.getMidY() - f->m_prev.getMidY();
			// Телепорт/портал/смерть — это не непрерывное движение, пропускаем
			if (std::sqrt(jx * jx + jy * jy) < 60.f) {
				float off = static_cast<float>(mod->getSettingValue<double>("offset"));
				queueTrailSpikes(f->m_prev, cur, off);
			}
		}

		f->m_prev = cur;
		f->m_hasPrev = true;
	}
};

// ---------------------------------------------------------------------------
// Редактор: создаём шипы из очереди.
// ---------------------------------------------------------------------------
class $modify(SpikeTrailEditor, LevelEditorLayer) {
	struct Fields {
		int m_count = 0;
	};

	void update(float dt) {
		bool playing = m_playbackMode == PlaybackMode::Playing;

		if (playing && !g_wasPlaying) {
			g_session++;
			g_queue.clear();
			m_fields->m_count = 0;
		}
		g_wasPlaying = playing;

		LevelEditorLayer::update(dt);

		if (!playing) {
			g_queue.clear();
			return;
		}

		auto mod = Mod::get();
		if (!mod->getSettingValue<bool>("enabled")) {
			g_queue.clear();
			return;
		}

		int id = static_cast<int>(mod->getSettingValue<int64_t>("spike-id"));
		int limit = static_cast<int>(mod->getSettingValue<int64_t>("max-objects"));

		for (auto const& req : g_queue) {
			if (m_fields->m_count >= limit) break;
			auto obj = this->createObject(id, req.pos, false);
			if (obj) {
				obj->setRotation(req.rot);
				m_fields->m_count++;
			}
		}
		g_queue.clear();
	}
};

// ---------------------------------------------------------------------------
// Переключатель в меню паузы редактора: кнопка с шипом и подписью
// (синхронизирована с настройкой мода). Включено — кнопка яркая,
// выключено — серая и полупрозрачная.
// ---------------------------------------------------------------------------
class $modify(SpikeTrailPause, EditorPauseLayer) {
	void customSetup() {
		EditorPauseLayer::customSetup();

		auto win = CCDirector::get()->getWinSize();
		int id = static_cast<int>(Mod::get()->getSettingValue<int64_t>("spike-id"));

		auto makeBtn = [id](bool on) -> CCNode* {
			CCSprite* bg = CCSprite::createWithSpriteFrameName(on ? "GJ_button_01.png" : "GJ_button_02.png");
			if (!bg) bg = CCSprite::createWithSpriteFrameName("GJ_button_01.png");
			if (!bg) bg = CCSprite::create();

			CCSprite* spike = nullptr;
			if (auto frame = ObjectToolbox::sharedState()->intKeyToFrame(id)) {
				spike = CCSprite::createWithSpriteFrameName(frame);
			}
			if (!spike) spike = CCSprite::createWithSpriteFrameName("spike_01_001.png");

			if (spike) {
				float side = std::max(spike->getContentSize().width, spike->getContentSize().height);
				float target = bg->getContentSize().width * 0.6f;
				if (side > 0.f) spike->setScale(target / side);
				spike->setPosition(bg->getContentSize() / 2.f);
				bg->addChild(spike);
			}

			if (!on) {
				bg->setColor(ccc3(110, 110, 110));
				bg->setOpacity(170);
				if (spike) {
					spike->setColor(ccc3(110, 110, 110));
					spike->setOpacity(170);
				}
			}
			return bg;
		};

		auto menu = CCMenu::create();
		menu->setPosition(ccp(0.f, 0.f));

		auto toggler = CCMenuItemToggler::create(
			makeBtn(false), makeBtn(true), this, menu_selector(SpikeTrailPause::onToggleSpikes)
		);
		toggler->setScale(0.8f);
		toggler->toggle(Mod::get()->getSettingValue<bool>("enabled"));
		// Слева снизу в меню паузы
		toggler->setPosition(ccp(35.f, 35.f));
		menu->addChild(toggler);

		auto label = CCLabelBMFont::create("Spike trail", "bigFont.fnt");
		label->setScale(0.45f);
		label->setAnchorPoint(ccp(0.f, 0.5f));
		label->setPosition(ccp(62.f, 35.f));
		menu->addChild(label);

		this->addChild(menu, 100);
	}

	void onToggleSpikes(CCObject* sender) {
		// В колбэке тоглер ещё хранит старое состояние
		auto t = static_cast<CCMenuItemToggler*>(sender);
		Mod::get()->setSettingValue<bool>("enabled", !t->isToggled());
	}
};
