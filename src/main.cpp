#include <RE/Skyrim.h>
#include <RE/S/SendHUDMessage.h>
#include <SKSE/SKSE.h>

#include <chrono>
#include <string>
#include <vector>

using namespace std::literals;

namespace TurnBasedMVP
{
    constexpr float MAX_MOVE_DISTANCE = 600.0f;
    constexpr float ENEMY_TURN_TIMEOUT = 4.5f;
    constexpr float COMBAT_SCAN_RADIUS = 6500.0f;
    constexpr float COMBAT_ESCAPE_RADIUS = 7500.0f;
    constexpr std::uint32_t KEY_END_TURN = 28;
    constexpr std::uint32_t KEY_EMERGENCY = 66;

    struct CombatState
    {
        bool enabled = true;
        bool inTurnCombat = false;
        std::vector<RE::FormID> queue;
        std::size_t currentIndex = 0;

        RE::NiPoint3 lastPos{};
        RE::NiPoint3 playerHoldPos{};
        float distanceMoved = 0.0f;
        bool actionUsed = false;
        bool moveLockedNotified = false;
        std::chrono::steady_clock::time_point turnStartTime;
    } g_state;

    void Notify(const std::string& a_text)
    {
        RE::SendHUDMessage::ShowHUDMessage(a_text.c_str());
        if (auto* console = RE::ConsoleLog::GetSingleton()) {
            console->Print(a_text.c_str());
        }
    }

    void SetActorFrozen(RE::Actor* a_actor, bool a_freeze)
    {
        if (!a_actor || a_actor->IsPlayerRef()) {
            return;
        }

        if (a_freeze) {
            a_actor->boolBits.set(RE::Actor::BOOL_BITS::kParalyzed);
            a_actor->StopMoving(1.0f);
        } else {
            a_actor->boolBits.reset(RE::Actor::BOOL_BITS::kParalyzed);
        }
    }

    void SetPlayerAttackAllowed(bool a_allowed)
    {
        if (auto* controls = RE::PlayerControls::GetSingleton()) {
            if (controls->attackBlockHandler) {
                controls->attackBlockHandler->SetInputEventHandlingEnabled(a_allowed);
            }
        }
    }

    void UnfreezeAllAndReset(bool a_notify = true)
    {
        for (auto id : g_state.queue) {
            if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(id)) {
                SetActorFrozen(actor, false);
            }
        }
        SetPlayerAttackAllowed(true);
        g_state.inTurnCombat = false;
        g_state.queue.clear();
        g_state.currentIndex = 0;

        if (a_notify) {
            Notify("[TurnBased] Combat OFF (Realtime)");
        }
    }

    RE::Actor* GetActiveActor()
    {
        if (g_state.queue.empty() || g_state.currentIndex >= g_state.queue.size()) {
            return nullptr;
        }
        return RE::TESForm::LookupByID<RE::Actor>(g_state.queue[g_state.currentIndex]);
    }

    void StartTurnForIndex(std::size_t a_index)
    {
        if (g_state.queue.empty()) {
            UnfreezeAllAndReset(false);
            return;
        }

        g_state.currentIndex = a_index % g_state.queue.size();
        auto* active = GetActiveActor();
        if (!active || active->IsDead()) {
            return;
        }

        for (auto id : g_state.queue) {
            if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(id)) {
                SetActorFrozen(actor, actor != active);
            }
        }

        g_state.lastPos = active->GetPosition();
        if (auto* player = RE::PlayerCharacter::GetSingleton()) {
            g_state.playerHoldPos = player->GetPosition();
        }
        g_state.distanceMoved = 0.0f;
        g_state.actionUsed = false;
        g_state.moveLockedNotified = false;
        g_state.turnStartTime = std::chrono::steady_clock::now();

        if (active->IsPlayerRef()) {
            SetPlayerAttackAllowed(true);
            Notify("[TurnBased] YOUR TURN (Enter = End Turn)");
        } else {
            SetPlayerAttackAllowed(false);
            Notify(std::string("[TurnBased] Enemy Turn: ") + active->GetName());
        }
    }

    void NextTurn()
    {
        if (!g_state.inTurnCombat || g_state.queue.empty()) {
            return;
        }

        std::erase_if(g_state.queue, [](RE::FormID id) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
            return !actor || (!actor->IsPlayerRef() && actor->IsDead());
        });

        if (g_state.queue.size() <= 1) {
            UnfreezeAllAndReset(true);
            return;
        }

        StartTurnForIndex(g_state.currentIndex + 1);
    }

    class AnimEventSink : public RE::BSTEventSink<RE::BSAnimationGraphEvent>
    {
    public:
        static AnimEventSink* GetSingleton()
        {
            static AnimEventSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(
            const RE::BSAnimationGraphEvent* a_event,
            RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
        {
            if (!g_state.inTurnCombat || !a_event || !a_event->holder) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* active = GetActiveActor();
            if (!active || a_event->holder != active) {
                return RE::BSEventNotifyControl::kContinue;
            }

            const auto& tag = a_event->tag;
            bool isActionFinished =
                (tag == "AttackStop"sv) ||
                (tag == "ArrowRelease"sv) ||
                (tag == "MRh_SpellFire_Event"sv) ||
                (tag == "MLh_SpellFire_Event"sv);

            if (isActionFinished) {
                if (active->IsPlayerRef()) {
                    if (!g_state.actionUsed) {
                        g_state.actionUsed = true;
                        SetPlayerAttackAllowed(false);
                        Notify("[TurnBased] Action spent (Press Enter)");
                    }
                } else {
                    NextTurn();
                }
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void ScanNewEnemies(RE::PlayerCharacter* a_player)
    {
        auto* npcKeyword = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeNPC");
        auto* processLists = RE::ProcessLists::GetSingleton();
        auto playerPos = a_player->GetPosition();

        if (!processLists) {
            return;
        }

        for (auto& handle : processLists->highActorHandles) {
            auto actor = handle.get();
            if (!actor || actor->IsPlayerRef() || actor->IsDead()) {
                continue;
            }
            if (actor->IsPlayerTeammate() || !actor->IsInCombat()) {
                continue;
            }
            if (npcKeyword && !actor->HasKeyword(npcKeyword)) {
                continue;
            }
            if (actor->GetPosition().GetDistance(playerPos) > COMBAT_SCAN_RADIUS) {
                continue;
            }

            auto id = actor->GetFormID();
            if (std::find(g_state.queue.begin(), g_state.queue.end(), id) == g_state.queue.end()) {
                g_state.queue.push_back(id);
                actor->AddAnimationGraphEventSink(AnimEventSink::GetSingleton());
                if (g_state.inTurnCombat) {
                    SetActorFrozen(actor, true);
                }
            }
        }
    }

    class InputEventSink : public RE::BSTEventSink<RE::InputEvent*>
    {
    public:
        static InputEventSink* GetSingleton()
        {
            static InputEventSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(
            RE::InputEvent* const* a_events,
            RE::BSTEventSource<RE::InputEvent*>*) override
        {
            if (!a_events) {
                return RE::BSEventNotifyControl::kContinue;
            }

            if (auto* ui = RE::UI::GetSingleton(); ui && ui->GameIsPaused()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            for (auto* event = *a_events; event; event = event->next) {
                if (event->eventType != RE::INPUT_EVENT_TYPE::kButton) {
                    continue;
                }
                auto* button = event->AsButtonEvent();
                if (!button || !button->IsDown()) {
                    continue;
                }

                if (button->GetIDCode() == KEY_EMERGENCY) {
                    g_state.enabled = !g_state.enabled;
                    if (!g_state.enabled) {
                        UnfreezeAllAndReset(true);
                    } else {
                        Notify("[TurnBased] Mode ENABLED");
                    }
                }

                if (g_state.inTurnCombat && button->GetIDCode() == KEY_END_TURN) {
                    auto* active = GetActiveActor();
                    if (active && active->IsPlayerRef()) {
                        NextTurn();
                    }
                }
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void OnPlayerUpdate(RE::PlayerCharacter* a_player)
    {
        if (!g_state.enabled || !a_player) {
            return;
        }

        if (!g_state.inTurnCombat) {
            if (a_player->IsInCombat()) {
                g_state.queue.clear();
                g_state.queue.push_back(a_player->GetFormID());
                ScanNewEnemies(a_player);
                if (g_state.queue.size() > 1) {
                    g_state.inTurnCombat = true;
                    StartTurnForIndex(0);
                } else {
                    g_state.queue.clear();
                }
            }
            return;
        }

        // Подхватываем в очередь новых врагов, которые сагрились уже в процессе боя
        ScanNewEnemies(a_player);

        // Выход из боя только если все враги мертвы или игрок убежал далеко (> 7500 юнитов)
        bool anyEnemyInRange = false;
        auto playerPos = a_player->GetPosition();
        for (auto id : g_state.queue) {
            if (id == a_player->GetFormID()) {
                continue;
            }
            if (auto* enemy = RE::TESForm::LookupByID<RE::Actor>(id); enemy && !enemy->IsDead()) {
                if (enemy->GetPosition().GetDistance(playerPos) <= COMBAT_ESCAPE_RADIUS) {
                    anyEnemyInRange = true;
                    break;
                }
            }
        }

        if (!anyEnemyInRange) {
            UnfreezeAllAndReset(true);
            return;
        }

        auto* active = GetActiveActor();
        if (!active || active->IsDead()) {
            NextTurn();
            return;
        }

        auto currentPos = active->GetPosition();
        float step = currentPos.GetDistance(g_state.lastPos);

        if (active->IsPlayerRef()) {
            if (g_state.distanceMoved + step > MAX_MOVE_DISTANCE) {
                a_player->SetPosition(g_state.lastPos, true);
                if (!g_state.moveLockedNotified) {
                    g_state.moveLockedNotified = true;
                    Notify("[TurnBased] Movement points spent!");
                }
            } else {
                g_state.distanceMoved += step;
                g_state.lastPos = currentPos;
            }
        } else {
            // В чужой ход удерживаем игрока на месте!
            a_player->SetPosition(g_state.playerHoldPos, true);

            g_state.distanceMoved += step;
            g_state.lastPos = currentPos;

            auto elapsed = std::chrono::duration<float>(
                std::chrono::steady_clock::now() - g_state.turnStartTime).count();

            if (elapsed >= ENEMY_TURN_TIMEOUT || g_state.distanceMoved >= MAX_MOVE_DISTANCE * 1.5f) {
                NextTurn();
            }
        }
    }

    struct PlayerUpdateHook
    {
        static void thunk(RE::PlayerCharacter* a_this, float a_delta)
        {
            func(a_this, a_delta);
            OnPlayerUpdate(a_this);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
            REL::Relocation<std::uintptr_t> playerVtbl{ RE::VTABLE_PlayerCharacter[0] };
            PlayerUpdateHook::func = playerVtbl.write_vfunc(0xAD, PlayerUpdateHook::thunk);

            if (auto* inputMgr = RE::BSInputDeviceManager::GetSingleton()) {
                inputMgr->AddEventSink(InputEventSink::GetSingleton());
            }
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    if (auto* messaging = SKSE::GetMessagingInterface()) {
        messaging->RegisterListener(TurnBasedMVP::OnMessage);
    }
    return true;
}
