#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>

#include <bit>
#include <cstring>
#include <unordered_set>

#include "align.hpp"

using namespace geode::prelude;
using spalign::Sample;

namespace {

constexpr int STARTPOS_ID = 31;
constexpr float ALIGNED_EPSILON = 0.01f; // menos del 1% de un tick a 1x
constexpr size_t MIN_SAMPLES = 10;
constexpr size_t VERIFY_TICKS = 120;
constexpr uint32_t TRACE_MAGIC = 0x31415053; // "SPA1"

// Estado de la grabacion y de la comprobacion en curso. Solo hay un editor a la vez.
struct Session {
	LevelEditorLayer* layer = nullptr;

	bool recording = false;
	uint64_t recordHash = 0;
	std::vector<Sample> recorded;
	bool savedIgnoreDamage = false;

	uint64_t traceHash = 0;
	std::vector<Sample> trace;

	bool verifying = false;
	std::optional<size_t> verifyBase;
	size_t verifyTicks = 0;
	float verifyError = 0.f;
} g;

float speedValue(Speed speed) {
	switch (speed) {
		case Speed::Slow: return 0.7f;
		case Speed::Fast: return 1.1f;
		case Speed::Faster: return 1.3f;
		case Speed::Fastest: return 1.6f;
		default: return 0.9f;
	}
}

std::optional<float> portalSpeed(int id) {
	switch (id) {
		case 200: return 0.7f;
		case 201: return 0.9f;
		case 202: return 1.1f;
		case 203: return 1.3f;
		case 1334: return 1.6f;
		default: return std::nullopt;
	}
}

std::vector<StartPosObject*> findStartPositions(LevelEditorLayer* layer) {
	std::vector<StartPosObject*> out;
	for (auto obj : CCArrayExt<GameObject*>(layer->m_objects)) {
		if (obj->m_objectID == STARTPOS_ID) out.push_back(static_cast<StartPosObject*>(obj));
	}
	std::stable_sort(out.begin(), out.end(), [](auto a, auto b) {
		return a->getPositionX() < b->getPositionX();
	});
	return out;
}

// Identifica el gameplay del nivel. Ignora StartPos y decoracion, y no depende del orden,
// para que una grabacion siga valiendo mientras no cambie nada que afecte al jugador.
uint64_t gameplayHash(LevelEditorLayer* layer) {
	auto mix = [](uint64_t h, uint64_t v) {
		h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
		return h * 0xff51afd7ed558ccdull;
	};
	auto quant = [](float v) { return static_cast<uint64_t>(std::llround(v * 20.f)); };

	uint64_t total = mix(1, static_cast<uint64_t>(layer->m_levelSettings->m_startSpeed));
	for (auto obj : CCArrayExt<GameObject*>(layer->m_objects)) {
		if (obj->m_objectID == STARTPOS_ID) continue;
		if (
			obj->m_objectType == GameObjectType::Decoration &&
			obj->m_classType != GameObjectClassType::Effect
		) continue;
		uint64_t h = mix(7, obj->m_objectID);
		h = mix(h, quant(obj->getPositionX()));
		h = mix(h, quant(obj->getPositionY()));
		h = mix(h, quant(obj->getRotation()));
		h = mix(h, quant(obj->getScaleX()));
		h = mix(h, quant(obj->getScaleY()));
		total += h;
	}
	return total;
}

std::filesystem::path tracePath(uint64_t hash) {
	return Mod::get()->getSaveDir() / "recorridos" / fmt::format("{:016x}.bin", hash);
}

void saveTrace(uint64_t hash, std::vector<Sample> const& trace) {
	auto path = tracePath(hash);
	if (auto res = file::createDirectoryAll(path.parent_path()); !res) {
		log::warn("No se pudo crear la carpeta de recorridos: {}", res.unwrapErr());
		return;
	}
	ByteVector data(sizeof(TRACE_MAGIC) + trace.size() * sizeof(Sample));
	std::memcpy(data.data(), &TRACE_MAGIC, sizeof(TRACE_MAGIC));
	std::memcpy(data.data() + sizeof(TRACE_MAGIC), trace.data(), trace.size() * sizeof(Sample));
	if (auto res = file::writeBinarySafe(path, data); !res) {
		log::warn("No se pudo guardar el recorrido: {}", res.unwrapErr());
	}
}

std::vector<Sample> loadTrace(uint64_t hash) {
	std::vector<Sample> trace;
	auto path = tracePath(hash);
	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) return trace;
	auto res = file::readBinary(path);
	if (!res) return trace;
	auto data = std::move(res).unwrap();
	uint32_t magic = 0;
	if (data.size() < sizeof(magic) || (data.size() - sizeof(magic)) % sizeof(Sample)) return trace;
	std::memcpy(&magic, data.data(), sizeof(magic));
	if (magic != TRACE_MAGIC) return trace;
	trace.resize((data.size() - sizeof(magic)) / sizeof(Sample));
	std::memcpy(trace.data(), data.data() + sizeof(magic), trace.size() * sizeof(Sample));
	return trace;
}

std::vector<Sample> estimateFor(LevelEditorLayer* layer, float endX) {
	std::vector<spalign::SpeedPortal> portals;
	for (auto obj : CCArrayExt<GameObject*>(layer->m_objects)) {
		auto speed = portalSpeed(obj->m_objectID);
		if (!speed || obj->m_isNoTouch) continue;
		auto rect = obj->getObjectRect();
		portals.push_back({ rect.getMinX(), rect.getMaxX(), *speed });
	}
	return spalign::estimate(
		std::move(portals), speedValue(layer->m_levelSettings->m_startSpeed), endX
	);
}

struct Entry {
	StartPosObject* object;
	std::optional<spalign::Hit> target;
	bool recorded = false;

	float offset() const {
		return target ? target->x - object->getPositionX() : 0.f;
	}
	bool aligned() const {
		return target && std::fabs(offset()) < ALIGNED_EPSILON;
	}
	bool speedMismatch() const {
		return target && object->m_startSettings &&
			std::fabs(speedValue(object->m_startSettings->m_startSpeed) - target->speed) > 0.05f;
	}
};

}

class $modify(AlignBaseLayer, GJBaseGameLayer) {
	// Se llama una vez por tick, antes de mover al jugador: la posicion aqui es el estado
	// desde el que parte el tick, el mismo que tiene un StartPos al aparecer.
	void processCommands(float dt, bool isHalfTick, bool isLastTick) {
		if (m_isEditor && static_cast<GJBaseGameLayer*>(g.layer) == this) this->sampleTick(isHalfTick);
		GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
	}

	void sampleTick(bool isHalfTick) {
		if (!g.recording && !g.verifying) return;
		if (isHalfTick && m_tickIndex % 2 == 0) return; // segunda mitad de un tick partido
		if (!m_player1 || m_player1->m_isDead) return;

		auto pos = m_player1->getPosition();
		if (g.recording) {
			g.recorded.push_back({ pos.x, pos.y, m_player1->m_playerSpeed });
			return;
		}

		if (!g.verifyBase) {
			auto hit = spalign::nearest(g.trace, pos.x, pos.y);
			if (!hit) {
				g.verifying = false;
				return;
			}
			g.verifyBase = hit->index;
		}
		size_t i = *g.verifyBase + g.verifyTicks;
		if (g.verifyTicks >= VERIFY_TICKS || i >= g.trace.size()) return;
		g.verifyError = std::max(g.verifyError, std::fabs(pos.x - g.trace[i].x));
		g.verifyTicks++;
	}
};

class $modify(AlignEditorUI, EditorUI) {
	struct Fields {
		bool enabled = false;
		bool uiVisible = true;
		int current = 0;
		std::vector<Entry> entries;
		std::unordered_set<int> dismissed;
		uint64_t signature = 0;
		Ref<CCNode> ghosts;
		CCNode* panel = nullptr;
		CCLabelBMFont* title = nullptr;
		CCLabelBMFont* status = nullptr;
		CCMenuItemSpriteExtra* toggle = nullptr;
		CCMenu* toggleMenu = nullptr;
	};

	static void onModify(auto& self) {
		// Despues de node-ids, para poder usar sus menus si estan.
		(void)self.setHookPriorityPost("EditorUI::init", Priority::Late);
	}

	bool init(LevelEditorLayer* layer) {
		g = Session {};
		g.layer = layer;
		if (!EditorUI::init(layer)) return false;

		auto fields = m_fields.self();
		fields->ghosts = CCNode::create();
		fields->ghosts->setID("ghosts"_spr);
		layer->m_objectLayer->addChild(fields->ghosts, 100000);

		auto sprite = ButtonSprite::create("SP", 24, true, "bigFont.fnt", "GJ_button_04.png", 24.f, .5f);
		fields->toggle = CCMenuItemExt::createSpriteExtra(sprite, [this](auto) {
			this->setAlignEnabled(!m_fields->enabled);
		});
		fields->toggle->setID("toggle"_spr);
		if (auto menu = typeinfo_cast<CCMenu*>(this->getChildByID("undo-menu"))) {
			menu->addChild(fields->toggle);
			menu->updateLayout();
		}
		else {
			fields->toggleMenu = CCMenu::create();
			fields->toggleMenu->setPosition({ 25.f, CCDirector::get()->getWinSize().height - 95.f });
			fields->toggleMenu->addChild(fields->toggle);
			this->addChild(fields->toggleMenu, 10);
		}

		this->createPanel();
		this->schedule(schedule_selector(AlignEditorUI::onAlignTick), 0.5f);
		return true;
	}

	void createPanel() {
		auto fields = m_fields.self();
		auto win = CCDirector::get()->getWinSize();
		CCSize size { 350.f, 66.f };

		auto panel = CCNode::create();
		panel->setID("panel"_spr);
		panel->setContentSize(size);
		panel->setAnchorPoint({ .5f, 1.f });
		panel->setPosition({ win.width / 2, win.height - 38.f });
		panel->setVisible(false);
		this->addChild(panel, 10);
		fields->panel = panel;

		auto bg = CCScale9Sprite::create("square02b_001.png", { 0, 0, 80, 80 });
		bg->setScale(.5f);
		bg->setContentSize(size * 2.f);
		bg->setColor({ 0, 0, 0 });
		bg->setOpacity(150);
		bg->setPosition(size / 2);
		panel->addChild(bg);

		fields->title = CCLabelBMFont::create("", "bigFont.fnt");
		fields->title->setPosition({ size.width / 2, 54.f });
		panel->addChild(fields->title);

		fields->status = CCLabelBMFont::create("", "chatFont.fnt");
		fields->status->setPosition({ size.width / 2, 38.f });
		panel->addChild(fields->status);

		auto menu = CCMenu::create();
		menu->setContentSize({ size.width - 10.f, 26.f });
		menu->ignoreAnchorPointForPosition(false);
		menu->setPosition({ size.width / 2, 16.f });
		menu->setLayout(RowLayout::create()->setGap(5.f));
		panel->addChild(menu);

		auto add = [&](char const* text, char const* bgName, geode::Function<void()> callback) {
			auto spr = ButtonSprite::create(text, "bigFont.fnt", bgName, .6f);
			spr->setScale(.5f);
			menu->addChild(CCMenuItemExt::createSpriteExtra(
				spr, [callback = std::move(callback)](auto) mutable { callback(); }
			));
		};
		add("<", "GJ_button_05.png", [this] { this->step(-1); });
		add(">", "GJ_button_05.png", [this] { this->step(1); });
		add("Reemplazar", "GJ_button_01.png", [this] { this->onReplaceCurrent(); });
		add("Dejar", "GJ_button_06.png", [this] { this->onDismissCurrent(); });
		add("Todos", "GJ_button_02.png", [this] { this->onReplaceAll(); });
		add("Grabar desde 0", "GJ_button_04.png", [this] { this->onRecord(); });
		menu->updateLayout();
	}

	void setAlignEnabled(bool enabled) {
		if (enabled && m_editorLayer->m_levelSettings->m_platformerMode) {
			Notification::create("StartPos Align no sirve en plataformas", NotificationIcon::Error)->show();
			return;
		}
		m_fields->enabled = enabled;
		m_fields->dismissed.clear();
		m_fields->current = 0;
		this->refresh();
		this->updateAlignVisibility();
		if (enabled) this->focusCurrent();
	}

	void updateAlignVisibility() {
		auto fields = m_fields.self();
		if (!fields->panel) return; // showUI puede llegar durante el init original
		bool show = fields->enabled && fields->uiVisible &&
			m_editorLayer->m_playbackMode == PlaybackMode::Not;
		fields->panel->setVisible(show);
		fields->ghosts->setVisible(fields->enabled && m_editorLayer->m_playbackMode == PlaybackMode::Not);
		if (fields->toggleMenu) fields->toggleMenu->setVisible(fields->uiVisible);
	}

	// Detecta cambios hechos por el usuario (mover, borrar, deshacer...) con el panel abierto.
	uint64_t computeSignature() {
		uint64_t sig = gameplayHash(m_editorLayer);
		for (auto obj : findStartPositions(m_editorLayer)) {
			for (uint64_t v : {
				static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj)),
				static_cast<uint64_t>(std::bit_cast<uint32_t>(obj->getPositionX())),
				static_cast<uint64_t>(std::bit_cast<uint32_t>(obj->getPositionY())),
				static_cast<uint64_t>(obj->m_startSettings ? static_cast<int>(obj->m_startSettings->m_startSpeed) : 0),
			}) sig = (sig ^ v) * 0x100000001b3ull;
		}
		return sig;
	}

	void onAlignTick(float) {
		if (!m_fields->enabled || m_editorLayer->m_playbackMode != PlaybackMode::Not) return;
		if (this->computeSignature() != m_fields->signature) this->refresh();
	}

	void refresh() {
		auto fields = m_fields.self();
		fields->entries.clear();
		fields->ghosts->removeAllChildren();
		if (!fields->enabled) return;

		uint64_t hash = gameplayHash(m_editorLayer);
		if (hash != g.traceHash) {
			g.trace = loadTrace(hash);
			g.traceHash = hash;
		}

		auto objects = findStartPositions(m_editorLayer);
		std::vector<Sample> estimated;
		if (!objects.empty()) {
			estimated = estimateFor(m_editorLayer, objects.back()->getPositionX() + 10.f);
		}
		for (auto obj : objects) {
			if (fields->dismissed.contains(obj->m_uniqueID)) continue;
			Entry entry { obj };
			entry.target = spalign::nearest(g.trace, obj->getPositionX(), obj->getPositionY());
			entry.recorded = entry.target.has_value();
			if (!entry.target) {
				// El recorrido calculado no tiene Y.
				entry.target = spalign::nearest(estimated, obj->getPositionX(), 0.f);
			}
			fields->entries.push_back(entry);
		}
		int count = static_cast<int>(fields->entries.size());
		fields->current = count ? std::clamp(fields->current, 0, count - 1) : 0;
		fields->signature = this->computeSignature();

		for (int i = 0; i < count; i++) {
			this->drawGhost(fields->entries[i], i == fields->current);
		}
		this->updateLabels();
	}

	void drawGhost(Entry const& entry, bool current) {
		if (!entry.target || entry.aligned()) return;
		auto ghosts = m_fields->ghosts;
		CCPoint target { entry.target->x, entry.object->getPositionY() };

		if (auto frame = entry.object->displayFrame()) {
			auto ghost = CCSprite::createWithSpriteFrame(frame);
			ghost->setPosition(target);
			ghost->setScaleX(entry.object->getScaleX());
			ghost->setScaleY(entry.object->getScaleY());
			ghost->setRotation(entry.object->getRotation());
			ghost->setColor(entry.recorded ? ccColor3B { 90, 255, 120 } : ccColor3B { 255, 210, 80 });
			ghost->setOpacity(current ? 140 : 80);
			ghosts->addChild(ghost);
		}

		if (!current) return;
		// La correccion es de ~1 unidad como mucho: las lineas la hacen visible.
		auto draw = CCDrawNode::create();
		draw->m_bUseArea = false;
		auto line = [&](float x, float half, float width, ccColor4F color) {
			draw->drawSegment({ x, target.y - half }, { x, target.y + half }, width, color);
		};
		line(entry.object->getPositionX(), 30.f, .06f, { 1.f, .25f, .25f, .9f });
		line(target.x, 30.f, .06f, { .3f, 1.f, .4f, .9f });
		ghosts->addChild(draw, 1);
	}

	void setLabel(CCLabelBMFont* label, std::string const& text, float scale, ccColor3B color) {
		label->setString(text.c_str());
		label->setColor(color);
		label->limitLabelWidth(335.f, scale, .1f);
	}

	void updateLabels() {
		auto fields = m_fields.self();
		auto const white = ccColor3B { 255, 255, 255 };
		auto const green = ccColor3B { 120, 255, 140 };
		auto const yellow = ccColor3B { 255, 215, 90 };

		if (fields->entries.empty()) {
			this->setLabel(fields->title, "No hay StartPos por revisar", .4f, white);
			this->setLabel(fields->status, "", .7f, white);
			return;
		}
		auto const& e = fields->entries[fields->current];
		std::string what = "sin datos";
		if (e.aligned()) what = "alineado";
		else if (e.target) what = fmt::format("mover {:+.3f}", e.offset());
		this->setLabel(
			fields->title,
			fmt::format("StartPos {}/{}: {}", fields->current + 1, fields->entries.size(), what),
			.4f, e.aligned() && e.recorded ? green : white
		);

		if (e.speedMismatch()) {
			this->setLabel(fields->status, "Ojo: su velocidad no coincide con la que llevas ahi desde 0", .7f, yellow);
		}
		else if (e.recorded) {
			this->setLabel(fields->status, "Segun tu recorrido grabado desde 0", .7f, green);
		}
		else if (!g.trace.empty()) {
			this->setLabel(fields->status, "Estimado: la grabacion no pasa por este StartPos", .7f, yellow);
		}
		else {
			this->setLabel(fields->status, "Estimado: graba desde 0 para tener el valor exacto", .7f, yellow);
		}
	}

	void step(int delta) {
		auto fields = m_fields.self();
		int count = static_cast<int>(fields->entries.size());
		if (!count) return;
		fields->current = (fields->current + delta + count) % count;
		this->refresh();
		this->focusCurrent();
	}

	void focusCurrent() {
		auto fields = m_fields.self();
		if (fields->entries.empty()) return;
		auto pos = fields->entries[fields->current].object->getPosition();
		this->updateZoom(4.f);
		auto layer = m_editorLayer->m_objectLayer;
		auto win = CCDirector::get()->getWinSize();
		layer->setPosition(ccp(win.width / 2, win.height / 2) - pos * layer->getScale());
		this->constrainGameLayerPosition();
		this->updateSlider();
	}

	// Mueve los StartPos en una sola accion de deshacer. Devuelve cuantos movio.
	int replace(std::vector<Entry> const& entries) {
		auto objects = CCArray::create();
		for (auto const& e : entries) {
			if (e.target && !e.aligned()) objects->addObject(e.object);
		}
		if (!objects->count()) return 0;

		this->deselectAll();
		this->selectObjects(objects, true);
		this->createUndoObject(UndoCommand::Transform, false);
		for (auto const& e : entries) {
			if (!e.target || e.aligned()) continue;
			this->moveObject(e.object, { e.offset(), 0.f });
			if (float left = e.offset(); std::fabs(left) > ALIGNED_EPSILON) {
				log::warn("StartPos {} quedo a {} de su objetivo", e.object->m_uniqueID, left);
			}
		}
		this->updateButtons();
		this->updateObjectInfoLabel();
		return static_cast<int>(objects->count());
	}

	void onReplaceCurrent() {
		auto fields = m_fields.self();
		if (fields->entries.empty()) return;
		Entry entry = fields->entries[fields->current];
		if (!this->replace({ entry })) {
			Notification::create(
				entry.target ? "Este StartPos ya esta alineado" : "No hay datos para este StartPos",
				NotificationIcon::Info
			)->show();
		}
		this->refresh();
	}

	void onDismissCurrent() {
		auto fields = m_fields.self();
		if (fields->entries.empty()) return;
		fields->dismissed.insert(fields->entries[fields->current].object->m_uniqueID);
		this->refresh();
		this->focusCurrent();
	}

	void onReplaceAll() {
		auto run = [this] {
			this->refresh();
			int count = this->replace(m_fields->entries);
			Notification::create(fmt::format("{} StartPos movidos", count), NotificationIcon::Success)->show();
			this->refresh();
		};
		bool anyEstimated = std::ranges::any_of(m_fields->entries, [](Entry const& e) {
			return e.target && !e.recorded && !e.aligned();
		});
		if (!anyEstimated) return run();
		createQuickPopup(
			"StartPos Align",
			"Algunos valores son <cy>estimados</c>, no grabados. Quieres mover todos igualmente?",
			"Cancelar", "Mover",
			[run](auto, bool yes) mutable { if (yes) run(); }
		);
	}

	void onRecord() {
		if (g.trace.empty()) return this->startRecording();
		createQuickPopup(
			"StartPos Align",
			fmt::format(
				"Ya hay un recorrido grabado hasta <cy>X = {:.0f}</c>. Quieres reemplazarlo?",
				g.trace.back().x
			),
			"Cancelar", "Grabar",
			[this](auto, bool yes) { if (yes) this->startRecording(); }
		);
	}

	void startRecording() {
		if (m_editorLayer->m_playbackMode != PlaybackMode::Not) return;

		g.recordHash = gameplayHash(m_editorLayer);
		g.recorded.clear();
		g.recorded.reserve(240 * 120);
		g.savedIgnoreDamage = m_editorLayer->m_ignoreDamage;
		g.recording = true;

		// El editor elige el StartPos al arrancar; se desactivan solo durante esa llamada.
		std::vector<LevelSettingsObject*> disabled;
		for (auto obj : findStartPositions(m_editorLayer)) {
			auto settings = obj->m_startSettings;
			if (settings && !settings->m_disableStartPos) {
				settings->m_disableStartPos = true;
				disabled.push_back(settings);
			}
		}
		this->onPlaytest(m_playtestBtn);
		for (auto settings : disabled) settings->m_disableStartPos = false;

		if (m_editorLayer->m_playbackMode != PlaybackMode::Playing) {
			g.recording = false;
			return;
		}
		m_editorLayer->m_ignoreDamage = true;
		Notification::create("Grabando desde 0 (sin morir). Para el playtest al terminar.", NotificationIcon::Info)->show();
	}

	void onPlaytest(CCObject* sender) {
		bool fresh = m_editorLayer->m_playbackMode == PlaybackMode::Not;
		EditorUI::onPlaytest(sender);
		if (fresh) {
			g.verifying = !g.recording && m_fields->enabled && !g.trace.empty() &&
				m_editorLayer->m_startPosObject;
			g.verifyBase.reset();
			g.verifyTicks = 0;
			g.verifyError = 0.f;
		}
		this->updateAlignVisibility();
	}

	void playtestStopped() {
		EditorUI::playtestStopped();
		this->refresh();
		this->updateAlignVisibility();
	}

	void showUI(bool show) {
		EditorUI::showUI(show);
		m_fields->uiVisible = show;
		this->updateAlignVisibility();
	}
};

class $modify(AlignEditorLayer, LevelEditorLayer) {
	void onStopPlaytest() {
		if (g.layer == this) this->finishSession();
		LevelEditorLayer::onStopPlaytest();
	}

	void finishSession() {
		if (g.recording) {
			g.recording = false;
			m_ignoreDamage = g.savedIgnoreDamage;
			if (g.recorded.size() < MIN_SAMPLES || std::fabs(g.recorded.front().x) > 0.01f) {
				Notification::create("Grabacion descartada: no empezo en 0 o fue muy corta", NotificationIcon::Error)->show();
			}
			else {
				g.trace = std::move(g.recorded);
				g.traceHash = g.recordHash;
				saveTrace(g.traceHash, g.trace);
				Notification::create(
					fmt::format("Recorrido grabado hasta X = {:.0f}", g.trace.back().x),
					NotificationIcon::Success
				)->show();
			}
			g.recorded.clear();
		}
		if (g.verifying) {
			g.verifying = false;
			if (g.verifyTicks >= MIN_SAMPLES) {
				bool ok = g.verifyError < ALIGNED_EPSILON;
				log::info("Comprobacion: {} ticks, desfase maximo {}", g.verifyTicks, g.verifyError);
				Notification::create(
					fmt::format("{}: desfase {:.3f} en {} ticks", ok ? "Alineado" : "No alineado", g.verifyError, g.verifyTicks),
					ok ? NotificationIcon::Success : NotificationIcon::Warning
				)->show();
			}
		}
	}
};
