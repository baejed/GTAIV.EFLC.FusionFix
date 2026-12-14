module;

#include <common.hxx>
#include <Xinput.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <asi_settings/asi_settings.hpp>
#include <upscaler/graphics_api.h>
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
        WORD lastRaw = 0;
        DWORD packetBias = 0;
    };
    PadState pads[XUSER_MAX_COUNT];

    // GTAIV.EFLC.FusionFix.controller.log next to the settings file: the hooks, whether the game reads the pad through
    // them and why the layout applies or not. A few hundred lines at most.
    std::mutex logLock;
    std::ofstream logFile;
    int32_t logLines = 0;

    void Log(const std::string& line)
    {
        std::lock_guard guard(logLock);
        if (!logFile.is_open() || logLines >= 400)
            return;
        ++logLines;
        SYSTEMTIME now;
        GetLocalTime(&now);
        char stamp[16];
        sprintf_s(stamp, "%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
        logFile << stamp << line << std::endl;
    }

    std::string Hex(WORD value)
    {
        char text[8];
        sprintf_s(text, "%04X", value);
        return text;
    }

    // Every XInput the game may read the pad with, each hooked once (Wine and Proton have their own builds of each)
    constexpr const wchar_t* XInputNames[] = { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput1_2.dll", L"xinput1_1.dll", L"xinput9_1_0.dll" };
    constexpr size_t XInputCount = std::size(XInputNames);
    SafetyHookInline xinputHooks[XInputCount];
    void* xinputTargets[XInputCount] = {};
    std::atomic<bool> xinputCalled[XInputCount] = {};
    // An XInput that calls another one's hooked function remaps once
    thread_local int32_t hookDepth = 0;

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
        const Context current = CurrentContext();
        static Context loggedCurrent = Context::Standard;
        if (current != loggedCurrent)
        {
            constexpr const char* names[] = { "standard", "GTA VI on foot", "GTA VI fist fight" };
            Log(std::string("Pad remap now ") + names[static_cast<int32_t>(current)]);
            loggedCurrent = current;
        }
        switch (current)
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

        static Stride loggedStride = Stride::None;
        static int32_t remapsLogged = 0;
        if (pad.stride != loggedStride)
        {
            constexpr const char* names[] = { "none", "run", "sprint" };
            Log(std::string("Stride ") + names[static_cast<int32_t>(pad.stride)]);
            loggedStride = pad.stride;
        }
        if (buttons != pad.lastRaw && remapsLogged < 40)
        {
            ++remapsLogged;
            Log("Buttons " + Hex(buttons) + " -> " + Hex(output));
        }
        pad.lastRaw = buttons;

        // The packet number changes with every change of the state, also the ones made here
        if (output != pad.lastButtons)
            ++pad.packetBias;
        pad.lastButtons = output;
        gamepad.wButtons = output;
        state.dwPacketNumber += pad.packetBias;
    }

    template <size_t N>
    DWORD WINAPI XInputGetStateHook(DWORD index, XINPUT_STATE* state)
    {
        ++hookDepth;
        const DWORD result = xinputHooks[N].stdcall<DWORD>(index, state);
        --hookDepth;
        if (!xinputCalled[N].exchange(true))
        {
            char name[32];
            sprintf_s(name, "%ls", XInputNames[N]);
            Log(std::string("The game reads the pad through ") + name + ", pad " + std::to_string(index) + ", result " + std::to_string(result));
        }
        if (hookDepth == 0 && result == ERROR_SUCCESS && state && index < XUSER_MAX_COUNT)
            Remap(pads[index], *state);
        return result;
    }

    template <size_t... N>
    constexpr auto MakeHookTable(std::index_sequence<N...>)
    {
        return std::array<void*, sizeof...(N)>{ reinterpret_cast<void*>(&XInputGetStateHook<N>)... };
    }
    const auto hookFunctions = MakeHookTable(std::make_index_sequence<XInputCount>{});

    // Hooks XInputGetState of each loaded XInput not hooked yet; 'load' loads xinput1_3 first, the game's own
    void HookXInput(bool load)
    {
        if (load)
            LoadLibraryW(L"xinput1_3.dll");
        for (size_t i = 0; i < XInputCount; ++i)
        {
            auto module = GetModuleHandleW(XInputNames[i]);
            if (!module || xinputHooks[i])
                continue;
            auto target = reinterpret_cast<void*>(GetProcAddress(module, "XInputGetState"));
            char name[32];
            sprintf_s(name, "%ls", XInputNames[i]);
            if (!target)
            {
                Log(std::string(name) + " has no XInputGetState");
                continue;
            }
            // A forwarded export: the same function as one hooked already
            bool hooked = false;
            for (size_t j = 0; j < XInputCount; ++j)
                hooked |= xinputTargets[j] == target;
            if (hooked)
            {
                Log(std::string(name) + " shares XInputGetState with a hooked XInput");
                continue;
            }
            xinputHooks[i] = safetyhook::create_inline(target, hookFunctions[i]);
            xinputTargets[i] = target;
            char address[16];
            sprintf_s(address, "%p", target);
            Log(std::string("Hook of ") + name + " (" + GetModulePath<std::string>(module) + ") at " + address + (xinputHooks[i] ? ": installed" : ": FAILED"));
        }
    }

    void Update()
    {
        ++frame;
        static auto layout = FusionFixSettings.GetRef("PREF_CONTROLLERLAYOUT");
        const int32_t layoutValue = layout ? layout->get() : -1;
        const bool pauseMenu = Natives::IsPauseMenuActive();
        const bool hasPed = CPlayer::getLocalPlayerPed() != 0;
        Ped ped = 0;
        bool control = false, onFoot = false, phone = false, minigame = false, melee = false;
        if (layoutValue == 1 && !pauseMenu && hasPed)
        {
            Natives::GetPlayerChar(Natives::GetPlayerId(), &ped);
            if (ped)
            {
                control = Natives::IsPlayerControlOn(Natives::GetPlayerId());
                onFoot = Natives::IsCharOnFoot(ped);
                phone = Natives::CanPhoneBeSeenOnScreen();
                minigame = Natives::IsMinigameInProgress();
                melee = Natives::IsCharInMeleeCombat(ped);
            }
        }
        Context next = Context::Standard;
        if (layoutValue == 1 && !pauseMenu && ped && control && onFoot && !phone && !minigame)
            next = melee ? Context::Melee : Context::OnFoot;

        static Context logged = Context::Standard;
        static std::string loggedReasons;
        const std::string reasons = "layout " + std::to_string(layoutValue) + ", pause menu " + std::to_string(pauseMenu) +
            ", player " + std::to_string(ped != 0) + ", control " + std::to_string(control) + ", on foot " + std::to_string(onFoot) +
            ", phone " + std::to_string(phone) + ", minigame " + std::to_string(minigame) + ", melee " + std::to_string(melee);
        if (next != logged || reasons != loggedReasons)
        {
            constexpr const char* names[] = { "standard", "GTA VI on foot", "GTA VI fist fight" };
            Log(std::string("Layout ") + names[static_cast<int32_t>(next)] + " (" + reasons + ")");
            logged = next;
            loggedReasons = reasons;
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
            using namespace ControllerLayout;
            if (auto cfg = SettingsPlugin().CfgPath(); !cfg.empty())
                logFile.open(cfg.parent_path() / L"GTAIV.EFLC.FusionFix.controller.log", std::ios::trunc);
            Log(std::string("Controller Layout, ") + rsc_ProductVersion + (FusionFixGraphicsApi::OnWine() ? ", Wine/Proton" : ", Windows"));

            // xinput1_3 is the game's; loading it here gives the game the same module later. XInputs the game loads
            // another way are hooked at its first frame.
            HookXInput(true);
            FusionFix::onGameInitEvent() += []() { HookXInput(false); };
            FusionFix::onGameProcessEvent() += Update;
        };
    }
} ControllerLayoutInit;
