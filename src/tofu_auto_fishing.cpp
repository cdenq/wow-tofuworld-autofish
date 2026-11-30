/*
 * Tofu Worldview: Auto-Fishing (fork cdenq/wow-tofuworld-autofish, branch tofu)
 *
 * Spell 900020 Auto-Fishing (spellbook, learned with Fishing) toggles buff 900021 "Fishing the Day Away...". While the buff is on, every AutoFish.Toggle.TickMs:
 * - a bobber with a bite is clicked for the player and the catch is looted straight into the bags;
 * - with no bobber out and nothing being cast, the player's highest Fishing rank is cast as a normal (non-triggered) spell, so the channel bar, the fishing pole requirement, and the stock errors all apply; it waits AutoFish.Toggle.RecastDelayMs after a catch and AutoFish.Toggle.RetryDelayMs after a cast that produced no bobber, and keeps trying;
 * - the AFK flag is cleared at every check (AutoFish.Toggle.PreventAfk).
 * - with AutoFish.Toggle.BlockIdleLogout, CMSG_LOGOUT_REQUEST from the player's client is refused (SMSG_LOGOUT_RESPONSE result 2, "You can't log out now"), so the client's own inactivity logout does not end the session. The client sends the same request for Logout and Exit Game, so those are refused too while the buff is on; ending the buff (one step, or casting Auto-Fishing again) makes them work again. A closed client or a dropped connection still logs out.
 * The buff ends when the player moves (aura interrupt flag MOVE, removed by the core), unequips the fishing pole (the core removes item-dependent auras), enters combat, has a catch that does not fit in the bags (exact per-item check by Player::StoreLootItem; the loot window stays open so nothing is lost), fails AutoFish.Toggle.MaxFailedCasts casts in a row, casts Auto-Fishing again, cancels the buff, dies, or logs out.
 *
 * Runs in PlayerScript::OnPlayerUpdate (the player's map thread), so it only touches that player's own objects. Per-player state lives in Player::CustomData. The logout check runs in ServerScript::CanPacketReceive, which WorldSession::Update calls just before the opcode's handler; CMSG_LOGOUT_REQUEST is PROCESS_THREADUNSAFE, so that is the world thread, the same thread and moment as the stock HandleLogoutRequestOpcode, which reads the player's auras too.
 * Random and addclass bots never learn the spell.
 *
 * Written against mod-playerbots/azerothcore-wotlk be923cb and cdenq/wow-tofuworld-playerbots tofu 877abcd.
 */

#include "Chat.h"
#include "CharacterPackets.h"
#include "Config.h"
#include "DataMap.h"
#include "GameObject.h"
#include "Log.h"
#include "Opcodes.h"
#include "LootMgr.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "RandomPlayerbotMgr.h"
#include "ScriptMgr.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "SpellScript.h"
#include "SpellScriptLoader.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <string>

namespace TofuAutoFish
{
    constexpr uint32 SPELL_AUTO_FISHING = 900020;
    constexpr uint32 SPELL_FISHING_BUFF = 900021;

    // Fishing ranks, highest first: Grand Master, Master, Artisan, Expert, Journeyman, Apprentice.
    constexpr uint32 FISHING_RANKS[] = { 51294, 33095, 18248, 7732, 7731, 7620 };

    char const* const STATE_KEY = "tofu_auto_fishing";

    struct Settings
    {
        bool enable = false;
        uint32 tickMs = 200;
        uint32 recastDelayMs = 500;
        uint32 retryDelayMs = 1000;
        uint32 maxFailedCasts = 5;
        bool preventAfk = true;
        bool blockIdleLogout = false;
    };

    Settings settings;

    struct State : public DataMap::Base
    {
        uint32 tickTimer = 0; // time since the last check
        uint32 waitMs = 0; // time left before the next cast attempt
        uint32 failedCasts = 0; // casts in a row that produced no bobber
        bool castPending = false; // a cast was made and no bobber has been seen since

        void Reset()
        {
            tickTimer = 0;
            waitMs = 0;
            failedCasts = 0;
            castPending = false;
        }
    };

    bool IsFishingRank(uint32 spellId)
    {
        for (uint32 rank : FISHING_RANKS)
            if (rank == spellId)
                return true;
        return false;
    }

    uint32 HighestFishingRank(Player* player)
    {
        for (uint32 rank : FISHING_RANKS)
            if (player->HasSpell(rank))
                return rank;
        return 0;
    }

    bool IsBot(Player* player)
    {
        return sRandomPlayerbotMgr.IsRandomBot(player) || sRandomPlayerbotMgr.IsAddclassBot(player);
    }

    State* GetState(Player* player)
    {
        return player->CustomData.GetDefault<State>(STATE_KEY);
    }

    void End(Player* player, char const* reason)
    {
        player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);
        ChatHandler(player->GetSession()).SendSysMessage(std::string("Fishing the Day Away has ended: ") + reason);
    }

    // The bobber of the player's current Fishing channel, if any.
    GameObject* GetBobber(Player* player)
    {
        ObjectGuid guid = player->GetGuidValue(UNIT_FIELD_CHANNEL_OBJECT);
        if (!guid.IsGameObject())
            return nullptr;

        GameObject* go = ObjectAccessor::GetGameObject(*player, guid);
        if (!go || go->GetGoType() != GAMEOBJECT_TYPE_FISHINGNODE || go->GetOwnerGUID() != player->GetGUID())
            return nullptr;

        // A used bobber waiting to be deleted no longer counts as "a bobber is out".
        if (go->getLootState() == GO_JUST_DEACTIVATED)
            return nullptr;

        return go;
    }

    // Stores every item of the open loot that is the player's to take. Player::StoreLootItem checks each item against the bags exactly (stacks included) and sends the stock error when it does not fit. Returns false if anything could not be stored; the loot window is then left open so the player can make room and take it by hand.
    bool LootEverything(Player* player)
    {
        ObjectGuid lootGuid = player->GetLootGUID();
        if (!lootGuid.IsGameObject())
            return true;

        // The bobber itself, or a fishing pool when the cast landed in one.
        GameObject* go = ObjectAccessor::GetGameObject(*player, lootGuid);
        if (!go)
            return true;

        Loot* loot = &go->loot;

        uint32 slots = uint32(loot->items.size());
        QuestItemMap const& questItems = loot->GetPlayerQuestItems();
        auto questItr = questItems.find(player->GetGUID());
        if (questItr != questItems.end())
            slots += uint32(questItr->second->size());

        bool allStored = true;
        for (uint32 slot = 0; slot < slots && slot <= 0xFF; ++slot)
        {
            QuestItem* questItem = nullptr;
            QuestItem* ffaItem = nullptr;
            QuestItem* condItem = nullptr;
            LootItem* item = loot->LootItemInSlot(slot, player, &questItem, &ffaItem, &condItem);
            if (!item)
                continue;

            bool looted = questItem ? questItem->is_looted : (ffaItem ? ffaItem->is_looted : (condItem ? condItem->is_looted : item->is_looted));
            if (looted || !item->AllowedForPlayer(player, loot->sourceWorldObjectGUID))
                continue;

            InventoryResult msg = EQUIP_ERR_OK;
            player->StoreLootItem(uint8(slot), loot, msg);
            if (msg != EQUIP_ERR_OK)
                allStored = false;
        }

        if (loot->gold > 0)
        {
            player->ModifyMoney(loot->gold);
            loot->gold = 0;
        }

        if (!allStored)
            return false;

        // The same release the client sends when it closes the loot window: deactivates the bobber, or counts one use of a fishing pool.
        player->GetSession()->DoLootRelease(lootGuid);
        return true;
    }

    void Update(Player* player, uint32 diff)
    {
        State* state = GetState(player);
        state->tickTimer += diff;
        if (state->tickTimer < settings.tickMs)
            return;

        uint32 elapsed = state->tickTimer;
        state->tickTimer = 0;

        if (settings.preventAfk && player->isAFK())
            player->ToggleAFK();

        if (!player->IsAlive())
        {
            player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);
            return;
        }

        if (player->IsInCombat())
        {
            End(player, "you entered combat.");
            return;
        }

        // Loot left open by a catch that did not fit: wait for the player.
        if (!player->GetLootGUID().IsEmpty())
            return;

        if (GameObject* bobber = GetBobber(player))
        {
            state->castPending = false;
            state->failedCasts = 0;

            if (bobber->getLootState() == GO_READY)
            {
                bobber->Use(player);
                if (!LootEverything(player))
                {
                    End(player, "your bags are full.");
                    return;
                }
                state->waitMs = settings.recastDelayMs;
            }
            return;
        }

        // Something else is being cast or channeled (a manual cast, the Fishing cast just made).
        if (player->IsNonMeleeSpellCast(false))
            return;

        if (state->waitMs > elapsed)
        {
            state->waitMs -= elapsed;
            return;
        }
        state->waitMs = 0;

        if (state->castPending)
        {
            state->castPending = false;
            ++state->failedCasts;
            if (settings.maxFailedCasts && state->failedCasts >= settings.maxFailedCasts)
            {
                End(player, (std::to_string(state->failedCasts) + " casts in a row did not land.").c_str());
                return;
            }
        }

        uint32 fishing = HighestFishingRank(player);
        if (!fishing)
        {
            End(player, "you do not know Fishing.");
            return;
        }

        player->CastSpell(player, fishing, TRIGGERED_NONE);
        state->castPending = true;
        state->waitMs = settings.retryDelayMs;
    }

    void GrantSpell(Player* player)
    {
        if (!settings.enable || IsBot(player) || player->HasSpell(SPELL_AUTO_FISHING) || !sSpellMgr->GetSpellInfo(SPELL_AUTO_FISHING))
            return;
        player->learnSpell(SPELL_AUTO_FISHING);
    }
}

using namespace TofuAutoFish;

class spell_tofu_auto_fishing : public SpellScript
{
    PrepareSpellScript(spell_tofu_auto_fishing);

    SpellCastResult CheckCast()
    {
        if (!settings.enable)
            return SPELL_FAILED_NOT_READY;
        return SPELL_CAST_OK;
    }

    void HandleDummy(SpellEffIndex /*effIndex*/)
    {
        Player* player = GetCaster() ? GetCaster()->ToPlayer() : nullptr;
        if (!player)
            return;

        if (player->HasAura(SPELL_FISHING_BUFF))
        {
            player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);
            return;
        }

        GetState(player)->Reset();
        player->AddAura(SPELL_FISHING_BUFF, player);
    }

    void Register() override
    {
        OnCheckCast += SpellCheckCastFn(spell_tofu_auto_fishing::CheckCast);
        OnEffectHitTarget += SpellEffectFn(spell_tofu_auto_fishing::HandleDummy, EFFECT_0, SPELL_EFFECT_DUMMY);
    }
};

class TofuAutoFishWorldScript : public WorldScript
{
public:
    TofuAutoFishWorldScript() : WorldScript("TofuAutoFishWorldScript", { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP }) { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        settings.enable = sConfigMgr->GetOption<bool>("AutoFish.Toggle.Enable", false);
        settings.tickMs = sConfigMgr->GetOption<uint32>("AutoFish.Toggle.TickMs", 200);
        settings.recastDelayMs = sConfigMgr->GetOption<uint32>("AutoFish.Toggle.RecastDelayMs", 500);
        settings.retryDelayMs = sConfigMgr->GetOption<uint32>("AutoFish.Toggle.RetryDelayMs", 1000);
        settings.maxFailedCasts = sConfigMgr->GetOption<uint32>("AutoFish.Toggle.MaxFailedCasts", 5);
        settings.preventAfk = sConfigMgr->GetOption<bool>("AutoFish.Toggle.PreventAfk", true);
        settings.blockIdleLogout = sConfigMgr->GetOption<bool>("AutoFish.Toggle.BlockIdleLogout", false);

        if (settings.tickMs < 50)
            settings.tickMs = 50;
    }

    void OnStartup() override
    {
        for (uint32 spellId : { SPELL_AUTO_FISHING, SPELL_FISHING_BUFF })
            if (!sSpellMgr->GetSpellInfo(spellId))
                LOG_ERROR("module", "mod-autofish (Tofu): spell {} is missing from spell_dbc; the module's SQL was not applied.", spellId);

        LOG_INFO("module", "mod-autofish (Tofu): Auto-Fishing {} (tick {} ms, recast {} ms, retry {} ms, max failed casts {}, prevent AFK {}, block idle logout {}).", settings.enable ? "enabled" : "disabled", settings.tickMs, settings.recastDelayMs, settings.retryDelayMs, settings.maxFailedCasts, settings.preventAfk ? 1 : 0, settings.blockIdleLogout ? 1 : 0);
    }
};

class TofuAutoFishServerScript : public ServerScript
{
public:
    TofuAutoFishServerScript() : ServerScript("TofuAutoFishServerScript", { SERVERHOOK_CAN_PACKET_RECEIVE }) { }

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (packet.GetOpcode() != CMSG_LOGOUT_REQUEST || !settings.enable || !settings.blockIdleLogout)
            return true;

        // Bots have no client; whatever logs them out is left alone.
        if (!session || session->IsHeadless())
            return true;

        Player* player = session->GetPlayer();
        if (!player || !player->IsInWorld() || !player->HasAura(SPELL_FISHING_BUFF))
            return true;

        // The same refusal the stock handler sends for a duel or a GM freeze: the client shows "You can't log out now" and stays in the world.
        WorldPackets::Character::LogoutResponse response;
        response.LogoutResult = 2;
        response.Instant = false;
        session->SendPacket(response.Write());

        ChatHandler(session).SendSysMessage("Auto-Fishing is on, so you were not logged out. Move or cast Auto-Fishing again to stop fishing, then log out.");
        return false;
    }
};

class TofuAutoFishPlayerScript : public PlayerScript
{
public:
    TofuAutoFishPlayerScript() : PlayerScript("TofuAutoFishPlayerScript", { PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_ON_LEARN_SPELL, PLAYERHOOK_ON_FORGOT_SPELL }) { }

    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        // Cheap early exit for everyone without the buff (bots included).
        if (!settings.enable || !player->HasAura(SPELL_FISHING_BUFF))
            return;

        Update(player, diff);
    }

    void OnPlayerLogin(Player* player) override
    {
        // The buff never survives a logout.
        player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);

        if (player->HasSkill(SKILL_FISHING))
            GrantSpell(player);
        else if (player->HasSpell(SPELL_AUTO_FISHING))
            player->removeSpell(SPELL_AUTO_FISHING, SPEC_MASK_ALL, false);
    }

    void OnPlayerLogout(Player* player) override
    {
        player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);
    }

    void OnPlayerLearnSpell(Player* player, uint32 spellId) override
    {
        // The skill may not be set yet inside this hook, so learning a rank grants the spell directly.
        if (IsFishingRank(spellId))
            GrantSpell(player);
    }

    void OnPlayerForgotSpell(Player* player, uint32 spellId) override
    {
        if (!IsFishingRank(spellId))
            return;

        // Deferred to the next tick: the core may still be walking the spell list (unlearning a profession removes every rank and its skill).
        player->m_Events.AddEventAtOffset([player]()
        {
            if (HighestFishingRank(player) || !player->HasSpell(SPELL_AUTO_FISHING))
                return;

            player->RemoveAurasDueToSpell(SPELL_FISHING_BUFF);
            player->removeSpell(SPELL_AUTO_FISHING, SPEC_MASK_ALL, false);
        }, 0ms);
    }
};

void AddSC_tofu_auto_fishing()
{
    RegisterSpellScript(spell_tofu_auto_fishing);
    new TofuAutoFishWorldScript();
    new TofuAutoFishServerScript();
    new TofuAutoFishPlayerScript();
}
