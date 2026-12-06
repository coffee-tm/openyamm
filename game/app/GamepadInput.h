#pragma once

#include "game/app/KeyboardBindings.h"

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace OpenYAMM::Game
{
enum class GamepadButton : uint8_t
{
    South = 0,
    East,
    West,
    North,
    LeftShoulder,
    RightShoulder,
    LeftTrigger,
    RightTrigger,
    Start,
    Back,
    LeftStick,
    RightStick,
    DpadUp,
    DpadDown,
    DpadLeft,
    DpadRight,
    Count
};

constexpr size_t GamepadButtonCount = static_cast<size_t>(GamepadButton::Count);

// Sentinel for a button that drives no action.
constexpr KeyboardAction GamepadUnboundAction = KeyboardAction::Count;

// Sentinel for a button that acts as the Escape key: opens the game menu in gameplay, closes screens otherwise.
constexpr KeyboardAction GamepadMenuAction = static_cast<KeyboardAction>(KeyboardActionCount + 1);

// Full deflection of the right stick looks this many mouse pixels per second at sensitivity 1.0.
constexpr float GamepadLookPixelsPerSecond = 900.0f;

// Full deflection of the right stick moves the emulated cursor this many pixels per second at sensitivity 1.0.
// It was 1100, which crosses a 1280-pixel screen in 1.2 s - and the pointer moved 50 pixels in a single frame at the
// console's 22 fps, so a button under it was never where the player aimed. 620 is the same deflections at roughly
// six tenths of the speed; the player's own [controls] mouse_sensitivity scales it from there.
constexpr float GamepadCursorPixelsPerSecond = 620.0f;
// In cursor mode the left stick scrolls the list under the pointer instead of pushing the pointer itself: a menu is
// hit-tested by position, so two sticks doing the same job left no way to scroll one.
constexpr float GamepadWheelRowsPerSecond = 12.0f;

// Trigger axes count as pressed above this fraction of full travel.
constexpr float GamepadTriggerPressThreshold = 0.5f;

// Two press edges of the same button closer together than this are one press: a stick click or a worn contact
// chatters for a few frames, and every edge it reports becomes an action (attack, cast, a menu item activated). 150 ms
// still allows the fastest deliberate tapping while swallowing the bounce.
constexpr uint64_t GamepadButtonDebounceNanoseconds = 150'000'000ULL;

// Back is two controls in one: tapped it does its own action (the inventory in play, "back" in a menu), held it is the
// layer shift for the second table. A press produces exactly one of the two, decided once, so a press that opens the
// inventory cannot close it again two frames later.
constexpr uint64_t GamepadLayerHoldNanoseconds = 300'000'000ULL;

struct GamepadButtonDefinition
{
    GamepadButton button = GamepadButton::South;
    std::string_view iniKey;
    std::string_view label;
    KeyboardAction defaultAction = GamepadUnboundAction;
};

size_t gamepadButtonIndex(GamepadButton button);
const std::array<GamepadButtonDefinition, GamepadButtonCount> &gamepadButtonDefinitions();
std::array<KeyboardAction, GamepadButtonCount> createDefaultGamepadActions();

// The second table: what the buttons do while the layer button (Back) is held. It is a separate table rather than an
// alternate set of defaults so that both layers can be rebound independently.
const std::array<GamepadButtonDefinition, GamepadButtonCount> &gamepadLayerButtonDefinitions();
std::array<KeyboardAction, GamepadButtonCount> createDefaultGamepadLayerActions();

// Action names are the [input] ini keys ("attack", "cast_ready", ...), "menu" (Escape) or "none".
KeyboardAction parseGamepadActionName(const std::string &name);
std::string gamepadActionName(KeyboardAction action);

struct GamepadSettings
{
    bool enabled = true;
    float deadzone = 0.25f;
    float lookSensitivity = 1.0f;
    bool invertLookY = false;
    std::array<KeyboardAction, GamepadButtonCount> actions = createDefaultGamepadActions();
    std::array<KeyboardAction, GamepadButtonCount> layerActions = createDefaultGamepadLayerActions();

    KeyboardAction action(GamepadButton button) const
    {
        return actions[gamepadButtonIndex(button)];
    }

    void setAction(GamepadButton button, KeyboardAction action)
    {
        actions[gamepadButtonIndex(button)] = action;
    }

    KeyboardAction layerAction(GamepadButton button) const
    {
        return layerActions[gamepadButtonIndex(button)];
    }

    void setLayerAction(GamepadButton button, KeyboardAction action)
    {
        layerActions[gamepadButtonIndex(button)] = action;
    }
};

// Snapshot of the most recent pad state. Axes are -1..1 with SDL's convention (positive Y is down).
struct GamepadState
{
    bool connected = false;
    std::array<bool, GamepadButtonCount> buttons = {};
    float leftX = 0.0f;
    float leftY = 0.0f;
    float rightX = 0.0f;
    float rightY = 0.0f;
};

struct GamepadFrameResult
{
    std::array<bool, KeyboardActionCount> actionHeld = {};
    float lookDeltaX = 0.0f;
    float lookDeltaY = 0.0f;
    bool movementActive = false;
    // Cursor mode only: right stick drives the pointer, A/B click, Back acts as Escape.
    float cursorDeltaX = 0.0f;
    float cursorDeltaY = 0.0f;
    // Cursor mode only: rows the left stick scrolled this frame (positive scrolls up, as the mouse wheel does).
    float cursorWheelRows = 0.0f;
    bool cursorLeftHeld = false;
    bool cursorRightHeld = false;
    // Escape is held by a button bound to the menu action, or for the single frame a Back tap is released in cursor
    // mode (the caller sets it; Back itself is never mapped here).
    bool escapeHeld = false;
};

// On Switch builds the SDL face-button events are swapped to the Xbox-style positions used by the default actions
// (console A maps to South, console B to East), after SDL has been asked for positional button labels.
//
// Pure mapping from pad state to gameplay actions and look motion for one frame.
// In cursor mode (a menu, inventory, dialog or any screen with a free cursor is open) the right
// stick moves the pointer and the A and B buttons become its clicks. Back is not mapped here: it is the layer key, and
// the caller turns its released tap into the inventory or Escape (see GamepadLayerHoldNanoseconds).
GamepadFrameResult mapGamepadFrame(
    const GamepadState &state,
    const GamepadSettings &settings,
    float deltaSeconds,
    bool cursorMode = false,
    bool layerActive = false,
    // A screen, a dialog or a spell target is open: East is the console's cancel there instead of the action it holds.
    bool cancelOnEast = false,
    // That cancel already closed something and East is still down: the press belongs to the cancel, so it does nothing.
    bool swallowEast = false,
    // [controls] mouse_sensitivity as a factor, because the cursor this drives is the same pointer the mouse moves: a
    // player who slowed the mouse down meant this pointer too, and it used to read the look sensitivity instead, so
    // the setting did nothing here and changing it slowed the 3D camera as well.
    float cursorSensitivity = 1.0f);

bool isGamepadSdlEvent(const SDL_Event &event);

// Owns opened SDL gamepads and folds their events into a single GamepadState.
class GamepadInput
{
public:
    GamepadInput() = default;
    ~GamepadInput();
    GamepadInput(const GamepadInput &) = delete;
    GamepadInput &operator=(const GamepadInput &) = delete;

    void handleSdlEvent(const SDL_Event &event);
    const GamepadState &state() const;
    // Once one pad owns the state, the console's other seven idle slots are closed: they cannot provide input and
    // every one of them still feeds the event queue. A reconnect sends ADDED again and is opened then.
    void pruneIdleGamepads();

private:
    void openGamepad(SDL_JoystickID id);
    void closeGamepad(SDL_JoystickID id);
    void closeAll();
    bool acceptsPadEvent(SDL_JoystickID id, bool claims);

    std::vector<std::pair<SDL_JoystickID, SDL_Gamepad *>> m_gamepads;
    // The only pad allowed to write m_state; see acceptsPadEvent.
    SDL_JoystickID m_activePad = 0;
    GamepadState m_state = {};
    // When each button last produced a press edge, for the debounce above.
    std::array<uint64_t, GamepadButtonCount> m_lastButtonDownNanoseconds = {};
};
} // namespace OpenYAMM::Game
