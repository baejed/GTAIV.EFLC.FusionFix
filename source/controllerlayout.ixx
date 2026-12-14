module;

#include <common.hxx>
#include <Xinput.h>
#include <atomic>
#include "OverlayInput.hpp"

export module controllerlayout;

import common;
import comvars;
import natives;
import settings;

// Controller Layout GTA VI: the on-foot buttons of GTA VI's default layout, made from GTA IV's by remapping the pad
// state the game reads (XInputGetState). Click the left stick to run and again to sprint, A jumps and climbs, B
// crouches, X attacks and reloads. Vehicles, menus, the phone, minigames and cutscenes keep GTA IV's buttons; in a fist
// fight only punch (X) and kick (B) trade places, A still blocks and dodges.
//
// GTA IV, standard layout: tap A to sprint (hold to run), X jumps, B attacks and reloads, left stick click crouches;
// locked on in a fight B punches, X kicks, A blocks and dodges.
namespace ControllerLayout
{
    enum class Context : int32_t
    {
        Standard, // GTA IV's buttons
        OnFoot,   // the GTA VI layout
        Melee,    // in a fist fight: punch and kick trade places
    };

    enum class Stride
    {
        None,
        Run,    // A held: GTA IV runs
        Sprint, // A tapped: GTA IV sprints
    };

    // Written by the game's update, read where the game reads the pad
    std::atomic<Context> context = Context::Standard;
    std::atomic<uint64_t> contextTime = 0;
    std::atomic<uint32_t> frame = 0;

    // The context is stale once the game stops updating it (pause menu, loading screens): the pad is GTA IV's then
    constexpr uint64_t ContextLifetimeMs = 250;
    // The stride stops after the stick rests this long (direction changes pass through the dead zone)
    constexpr uint64_t StopDelayMs = 300;
    // Sprinting presses A for this many frames, then releases it as long: the game sprints on repeated taps
    constexpr uint32_t TapFrames = 2;

    struct PadState
    {
        Stride stride = Stride::None;
        bool wasClicked = false;
        uint64_t lastMove = 0;
        WORD lastButtons = 0;
        DWORD packetBias = 0;
    };
    PadState pads[XUSER_MAX_COUNT];

    SafetyHookInline shXInputGetState;

    Context CurrentContext()
    {
        if (GTAIVOverlay::BlocksInput() || (CMenuManager::m_MenuActive && *CMenuManager::m_MenuActive))
            return Context::Standard;
        if (GetTickCount64() - contextTime.load() > ContextLifetimeMs)
            return Context::Standard;
        return context.load();
    }

    void Remap(PadState& pad, XINPUT_STATE& state)
    {
        auto& gamepad = state.Gamepad;
        const WORD buttons = gamepad.wButtons;
        const bool clicked = (buttons & XINPUT_GAMEPAD_LEFT_THUMB) != 0;
        const bool click = clicked && !pad.wasClicked;
        pad.wasClicked = clicked;

        const uint64_t now = GetTickCount64();
        const int64_t x = gamepad.sThumbLX, y = gamepad.sThumbLY;
        const int64_t deadZone = XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE;
        if (x * x + y * y > deadZone * deadZone)
            pad.lastMove = now;
        const bool moving = now - pad.lastMove <= StopDelayMs;

        WORD output = buttons;
        switch (CurrentContext())
        {
        case Context::Standard:
            pad.stride = Stride::None;
            break;

        case Context::Melee:
            pad.stride = Stride::None;
            output &= ~(XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_B);
            if (buttons & XINPUT_GAMEPAD_X) output |= XINPUT_GAMEPAD_B; // punch
            if (buttons & XINPUT_GAMEPAD_B) output |= XINPUT_GAMEPAD_X; // kick
            break;

        case Context::OnFoot:
            if (!moving)
                pad.stride = Stride::None;
            else if (click)
                pad.stride = pad.stride == Stride::None ? Stride::Run : Stride::Sprint;

            output &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_LEFT_THUMB);
            if (buttons & XINPUT_GAMEPAD_A) output |= XINPUT_GAMEPAD_X;          // jump, climb
            if (buttons & XINPUT_GAMEPAD_B) output |= XINPUT_GAMEPAD_LEFT_THUMB; // crouch
            if (buttons & XINPUT_GAMEPAD_X) output |= XINPUT_GAMEPAD_B;          // attack, reload
            if (pad.stride == Stride::Run || (pad.stride == Stride::Sprint && (frame.load() / TapFrames) % 2 == 0))
                output |= XINPUT_GAMEPAD_A;
            break;
        }

        // The packet number changes with every change of the state, also the ones made here
        if (output != pad.lastButtons)
            ++pad.packetBias;
        pad.lastButtons = output;
        gamepad.wButtons = output;
        state.dwPacketNumber += pad.packetBias;
    }

    DWORD WINAPI XInputGetStateHook(DWORD index, XINPUT_STATE* state)
    {
        const DWORD result = shXInputGetState.stdcall<DWORD>(index, state);
        if (result == ERROR_SUCCESS && state && index < XUSER_MAX_COUNT)
            Remap(pads[index], *state);
        return result;
    }

    void Update()
    {
        ++frame;
        static auto layout = FusionFixSettings.GetRef("PREF_CONTROLLERLAYOUT");
        Context next = Context::Standard;
        if (layout->get() && !Natives::IsPauseMenuActive() && CPlayer::getLocalPlayerPed())
        {
            Ped ped = 0;
            Natives::GetPlayerChar(Natives::GetPlayerId(), &ped);
            if (ped && Natives::IsPlayerControlOn(Natives::GetPlayerId()) && Natives::IsCharOnFoot(ped) &&
                !Natives::CanPhoneBeSeenOnScreen() && !Natives::IsMinigameInProgress())
                next = Natives::IsCharInMeleeCombat(ped) ? Context::Melee : Context::OnFoot;
        }
        context = next;
        contextTime = GetTickCount64();
    }
}

class ControllerLayoutInit
{
public:
    ControllerLayoutInit()
    {
        FusionFix::onInitEvent() += []()
        {
            // The DLL the game reads the pad with; loading it here gives the game the same module later
            auto module = LoadLibraryW(L"xinput1_3.dll");
            auto getState = module ? GetProcAddress(module, "XInputGetState") : nullptr;
            if (getState)
                ControllerLayout::shXInputGetState = safetyhook::create_inline(reinterpret_cast<void*>(getState), ControllerLayout::XInputGetStateHook);

            FusionFix::onGameProcessEvent() += ControllerLayout::Update;
        };
    }
} ControllerLayoutInit;
