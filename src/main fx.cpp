#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/ui/GeodeUI.hpp>

#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/PlayerFireBoostSprite.hpp>

#include <Geode/modify/CCCircleWave.hpp>
#include <Geode/modify/CCMotionStreak.hpp>
#include <Geode/modify/CCParticleBatchNode.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/GhostTrailEffect.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/OptionsLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RingObject.hpp>

using namespace geode::prelude;

// Cached copies of the settings, so the draw hooks stay cheap.
namespace opt {
    bool noParticles, noSpiderEffect, solidWave, noShipFire, noTrail, noGhostTrail,
        noDashFire, noBoostFire, noWavePulse, noShake, noDeathEffect,
        noRespawnEffect, noCircles, noOrbPulse, noOrbTrail;
}

static void watch(char const* key, bool& value) {
    value = Mod::get()->getSettingValue<bool>(key);
    listenForSettingChanges<bool>(key, [&value](bool updated) { value = updated; });
}

$on_mod(Loaded) {
    watch("no-particles", opt::noParticles);
    watch("no-spider-effect", opt::noSpiderEffect);
    watch("solid-wave", opt::solidWave);
    watch("no-ship-fire", opt::noShipFire);
    watch("no-trail", opt::noTrail);
    watch("no-ghost-trail", opt::noGhostTrail);
    watch("no-dash-fire", opt::noDashFire);
    watch("no-boost-fire", opt::noBoostFire);
    watch("no-wave-pulse", opt::noWavePulse);
    watch("no-shake", opt::noShake);
    watch("no-death-effect", opt::noDeathEffect);
    watch("no-respawn-effect", opt::noRespawnEffect);
    watch("no-circles", opt::noCircles);
    watch("no-orb-pulse", opt::noOrbPulse);
    watch("no-orb-trail", opt::noOrbTrail);
}

// ---------- particles and trails ----------

// True for a player's trail or ship fire node that should not be drawn.
static bool isHiddenPlayerNode(CCNode* node) {
    auto game = GJBaseGameLayer::get();
    if (!game) return false;

    for (auto player : {game->m_player1, game->m_player2}) {
        if (!player) continue;
        if (opt::noTrail && node == player->m_regularTrail) return true;
        if (!opt::noShipFire) continue;
        if (node == player->m_shipStreak) return true;
        if (player->m_isShip &&
            (node == player->m_shipClickParticles || node == player->m_trailingParticles)) {
            return true;
        }
    }
    return false;
}

class $modify(CCParticleSystemQuad) {
    void draw() {
        if (opt::noParticles || isHiddenPlayerNode(this)) return;
        CCParticleSystemQuad::draw();
    }
};

class $modify(CCParticleBatchNode) {
    void draw() {
        if (!opt::noParticles) CCParticleBatchNode::draw();
    }
};

class $modify(CCMotionStreak) {
    void draw() {
        if (!isHiddenPlayerNode(this)) CCMotionStreak::draw();
    }
};

class $modify(HardStreak) {
    void updateStroke(float dt) {
        bool solid = m_isSolid;
        float pulse = m_pulseSize;
        if (opt::solidWave) m_isSolid = true;
        if (opt::noWavePulse) m_pulseSize = 1.f;
        HardStreak::updateStroke(dt);
        // put the old values back so toggling works mid-level
        m_isSolid = solid;
        m_pulseSize = pulse;
    }
};

class $modify(GhostTrailEffect) {
    void trailSnapshot(float dt) {
        if (!opt::noGhostTrail) GhostTrailEffect::trailSnapshot(dt);
    }
};

// ---------- player effects ----------

class $modify(CCCircleWave) {
    void draw() {
        if (!opt::noCircles) CCCircleWave::draw();
    }
};

// The beat pulse scales orbs through setRScale; 1 is their normal size.
class $modify(RingObject) {
    void setRScale(float scale) {
        RingObject::setRScale(opt::noOrbPulse ? 1.f : scale);
    }
};

class $modify(PlayerObject) {
    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (!opt::noSpiderEffect) PlayerObject::playSpiderDashEffect(from, to);
    }

    void playDeathEffect() {
        if (!opt::noDeathEffect) PlayerObject::playDeathEffect();
    }

    void playSpawnEffect() {
        if (!opt::noRespawnEffect) PlayerObject::playSpawnEffect();
    }
};

static void hideFire(PlayerObject* player) {
    if (!player) return;
    auto hide = [](CCNode* node) {
        if (node) node->setVisible(false);
    };
    if (opt::noDashFire) hide(player->m_dashFireSprite);
    if (opt::noBoostFire) {
        hide(player->m_robotFire);
        hide(player->m_swingFireTop);
        hide(player->m_swingFireMiddle);
        hide(player->m_swingFireBottom);
    }
}

// Emptying a streak every frame removes it without relying on the draw hook.
static void clearTrails(PlayerObject* player) {
    if (!player) return;
    bool flying = player->m_isShip || player->m_isBird || player->m_isDart || player->m_isSwing;
    // in cube, ball, robot and spider the trail comes from orbs, pads and gravity portals
    if (player->m_regularTrail && (opt::noTrail || (opt::noOrbTrail && !flying))) {
        player->m_regularTrail->reset();
    }
    if (player->m_shipStreak && opt::noShipFire) {
        player->m_shipStreak->reset();
    }
}

class $modify(GJBaseGameLayer) {
    void update(float dt) {
        GJBaseGameLayer::update(dt);
        hideFire(m_player1);
        hideFire(m_player2);
        clearTrails(m_player1);
        clearTrails(m_player2);
    }

    void shakeCamera(float duration, float strength, float interval) {
        if (!opt::noShake) GJBaseGameLayer::shakeCamera(duration, strength, interval);
    }
};

// ---------- menu buttons ----------

static CCMenuItemSpriteExtra* makeFxButton(CCObject* target, SEL_MenuHandler callback) {
    auto sprite = ButtonSprite::create("FX");
    sprite->setScale(0.6f);
    auto button = CCMenuItemSpriteExtra::create(sprite, target, callback);
    button->setID("fx-button"_spr);
    return button;
}

class $modify(FxPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto button = makeFxButton(this, menu_selector(FxPauseLayer::onFx));

        if (auto menu = this->getChildByIDRecursive("right-button-menu")) {
            menu->addChild(button);
            menu->updateLayout();
        }
        else {
            auto fallback = CCMenu::createWithItem(button);
            fallback->setPosition({30.f, 30.f});
            this->addChild(fallback, 10);
        }
    }

    void onFx(CCObject*) {
        openSettingsPopup(Mod::get(), false);
    }
};

class $modify(FxOptionsLayer, OptionsLayer) {
    void customSetup() {
        OptionsLayer::customSetup();
        auto button = makeFxButton(this, menu_selector(FxOptionsLayer::onFx));
        auto menu = CCMenu::createWithItem(button);
        menu->setPosition({CCDirector::get()->getWinSize().width - 35.f, 30.f});
        m_mainLayer->addChild(menu, 10);
    }

    void onFx(CCObject*) {
        openSettingsPopup(Mod::get(), false);
    }
};
