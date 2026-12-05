#pragma once

#include "game/app/GamepadInput.h"
#include "game/app/GameSettings.h"
#include "game/app/MobileJumpDoubleTapGesture.h"
#include "game/gameplay/GameplayInputFrame.h"
#include "game/gameplay/GameplayTouchControl.h"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>

namespace OpenYAMM::Game
{
class GameInputSystem
{
public:
    void handleSdlEvent(const SDL_Event &event);

    void updateFromEngineInput(
        int screenWidth,
        int screenHeight,
        float mouseWheelDelta,
        const GameSettings &settings,
        bool blockGameplayInput = false,
        bool mobileGameplayTouchControlsEnabled = true,
        bool mobileJumpGestureEnabled = true,
        bool mobileFlightControlsEnabled = false,
        bool mobileInspectControlEnabled = true,
        bool mobileLongPressInspectEnabled = false,
        std::span<const GameplayTouchControl> touchControls = {},
        // A screen, a dialog or a spell-targeting overlay is open: B is the console's cancel there, and only there.
        bool modalUiOpen = false);

    const GameplayInputFrame &frame() const;
    GameplayInputFrame &frame();
    bool consumeMobileDebugConsoleToggleRequested();
    void resetRelativeMouseMotion();
    void suppressMouseButtonsUntilReleased();
    // A window opened from play under a mouse click (a pedestal, an NPC, a house, a chest): the button that opened it
    // counts only once released, and a press in the next WindowClickGuardNanoseconds is dropped with its release, so
    // the second click of a quick double click does not land in the new window. Keys are never held back, and a
    // window opened with no click in the last ClickOpenedWindowNanoseconds is not guarded.
    void guardClicksAfterWindowOpened();

    static constexpr uint64_t WindowClickGuardNanoseconds = 250'000'000ULL;
    static constexpr uint64_t ClickOpenedWindowNanoseconds = 500'000'000ULL;

private:
    enum class MobileTouchRole
    {
        None,
        Movement,
        Camera,
        FlyUp,
        FlyDown,
        InspectModifier,
        InspectTarget,
        LongPressInspect,
        Hud,
        DebugConsoleGesture
    };

    struct MobileTouchPoint
    {
        bool active = false;
        SDL_FingerID fingerId = 0;
        MobileTouchRole role = MobileTouchRole::None;
        float startX = 0.0f;
        float startY = 0.0f;
        uint64_t startTimestampNanoseconds = 0;
        float x = 0.0f;
        float y = 0.0f;
        float deltaX = 0.0f;
        float deltaY = 0.0f;
        bool dragThresholdExceeded = false;
        bool dragStartDelivered = false;
        bool longPressCandidate = false;
        bool debugConsoleGestureCandidate = false;
        bool debugConsoleGestureTriggered = false;
    };

    GameplayInputFrame m_frame = {};
    GamepadInput m_gamepadInput;
    uint64_t m_lastGamepadFrameTickNanoseconds = 0;
    bool m_previousGamepadEscapeHeld = false;
    // Back is the layer key (GamepadLayerHoldNanoseconds): a short press is one tap, a long one holds the layer, and
    // neither repeats while the button stays down.
    bool m_gamepadLayerWasHeld = false;
    uint64_t m_gamepadLayerPressNanoseconds = 0;
    bool m_gamepadLayerActive = false;
    // A tap that was released this frame and still owes its action: the inventory out of a menu, Escape inside one.
    bool m_gamepadBackTap = false;
    // What the pointer overlay was told last frame, so its input can be reported once when it changes.
    bool m_pointerDrivenByGamepadPrevious = false;
    // B was the cancel that closed a screen and is still held: the frame after it closed, the same held button would
    // read as a fresh press and make the party jump. Held until B is released, so the press is spent where it started.
    bool m_gamepadCancelLatch = false;
    // The shoulder buttons scroll a menu (they are its only wheel); held state for their press edges.
    bool m_previousGamepadWheelUpHeld = false;
    bool m_previousGamepadWheelDownHeld = false;
#if defined(OPENYAMM_SWITCH)
    // The console has no mouse, so the emulated cursor's position has to live here: SDL_GetMouseState would report
    // (0, 0) every frame and any movement the pad applied would be lost before the next one.
    std::array<float, 2> m_gamepadCursorPosition = {0.0f, 0.0f};
    bool m_gamepadCursorReady = false;
    // The touchscreen's finger, as the last finger event reported it (normalized), and whether it is down.
    bool m_switchTouchActive = false;
    float m_switchTouchX = 0.0f;
    float m_switchTouchY = 0.0f;
    // Where the finger landed and when, which decides whether it was a tap (a click) or a hold (a held button).
    float m_switchTouchDownX = 0.0f;
    float m_switchTouchDownY = 0.0f;
    uint64_t m_switchTouchDownNanoseconds = 0;
    bool m_switchTouchDragging = false;
    // A tap's click: the left button is down for the frame the finger lifts on, and up again on the next one, both at
    // the point it lifted. Every widget in the game and in the menus activates on the release of a press that started
    // inside it, so a press without its release did nothing but swing; the pointer must stay put for the release too,
    // because otherwise it is back at the pad's cursor and the release lands outside the widget that was pressed.
    bool m_switchTouchClickPending = false;
    bool m_switchTouchClickReleasePending = false;
#endif
    std::optional<std::array<float, 2>> m_mobilePointerPosition;
    std::string m_pendingTextInput;
    std::array<uint16_t, SDL_SCANCODE_COUNT> m_pendingKeyboardPressCounts = {};
    std::array<bool, SDL_SCANCODE_COUNT> m_previousKeyboardHeld = {};
    // Keys held while gameplay input was blocked, ignored until released.
    std::array<bool, SDL_SCANCODE_COUNT> m_suppressKeyUntilReleased = {};
    // Left, middle and right button events not yet applied to a frame.
    std::array<std::deque<SDL_MouseButtonEvent>, 3> m_pendingMouseButtonEvents = {};
    // Mouse motion not yet applied to a frame, summed from motion events. SDL's own relative state also counts the
    // pointer position a compositor reports after a warp it did not make (Wayland), which turned the camera.
    float m_pendingRelativeMouseX = 0.0f;
    float m_pendingRelativeMouseY = 0.0f;
    std::array<bool, KeyboardActionCount> m_previousActionHeld = {};
    std::array<MobileTouchPoint, 8> m_mobileTouches = {};
    bool m_mobilePendingHudTap = false;
    float m_mobilePendingHudTapStartX = 0.0f;
    float m_mobilePendingHudTapStartY = 0.0f;
    float m_mobilePendingHudTapX = 0.0f;
    float m_mobilePendingHudTapY = 0.0f;
    bool m_mobilePendingHudRelease = false;
    float m_mobilePendingHudReleaseX = 0.0f;
    float m_mobilePendingHudReleaseY = 0.0f;
    bool m_mobilePendingHudDragRelease = false;
    bool m_mobilePendingHudDragStartDelivered = false;
    float m_mobilePendingHudDragStartX = 0.0f;
    float m_mobilePendingHudDragStartY = 0.0f;
    float m_mobilePendingHudDragReleaseX = 0.0f;
    float m_mobilePendingHudDragReleaseY = 0.0f;
    bool m_mobilePendingCameraTap = false;
    uint64_t m_mobilePendingCameraTapTimestampNanoseconds = 0;
    float m_mobilePendingCameraTapX = 0.0f;
    float m_mobilePendingCameraTapY = 0.0f;
    MobileJumpDoubleTapGesture m_mobileJumpDoubleTapGesture;
    bool m_mobileDebugConsoleToggleRequested = false;
    bool m_previousLeftMouseButtonHeld = false;
    bool m_previousRightMouseButtonHeld = false;
    bool m_previousMiddleMouseButtonHeld = false;
    bool m_suppressLeftMouseButtonUntilReleased = false;
    bool m_suppressRightMouseButtonUntilReleased = false;
    bool m_suppressMiddleMouseButtonUntilReleased = false;
    // The last mouse button press (SDL ticks), and the end of the click guard (0 when none).
    uint64_t m_lastMouseButtonDownNanoseconds = 0;
    uint64_t m_clickGuardUntilNanoseconds = 0;
};
} // namespace OpenYAMM::Game
