#include "game/app/GamepadInput.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iostream>

namespace OpenYAMM::Game
{
namespace
{
// The play table follows upstream's controller support (pjasicek/openyamm#59), which puts the four face buttons where
// an action game puts them and leaves the D-pad for the keys a keyboard player reaches for constantly. The physical
// positions differ on a Switch pad; SDL reports positions, and the face buttons are swapped so that A stays the bottom
// button (see sdlButtonToGamepadButton).
const std::array<GamepadButtonDefinition, GamepadButtonCount> GamepadButtons = {{
    {GamepadButton::South, "a", "A", KeyboardAction::Trigger},
    {GamepadButton::East, "b", "B", KeyboardAction::Jump},
    {GamepadButton::West, "x", "X", KeyboardAction::Attack},
    {GamepadButton::North, "y", "Y", KeyboardAction::Cast},
    {GamepadButton::LeftShoulder, "lb", "LB", KeyboardAction::Combat},
    {GamepadButton::RightShoulder, "rb", "RB", KeyboardAction::CharCycle},
    {GamepadButton::LeftTrigger, "lt", "LT", KeyboardAction::Use},
    {GamepadButton::RightTrigger, "rt", "RT", KeyboardAction::CastReady},
    {GamepadButton::Start, "start", "Start", GamepadMenuAction},
    // Tapped, not held: Back is the layer key, and its tap is turned into the inventory (or Escape) by the caller.
    {GamepadButton::Back, "back", "Back", KeyboardAction::Inventory},
    {GamepadButton::LeftStick, "l3", "L3", KeyboardAction::Rest},
    {GamepadButton::RightStick, "r3", "R3", KeyboardAction::QuickRef},
    // The D-pad no longer walks: the left stick does that, and mapping both left four keys that did nothing new. These
    // are the four a keyboard player uses all the time and a pad had no room for.
    {GamepadButton::DpadUp, "dpad_up", "D-Pad Up", KeyboardAction::QuickItem1},
    {GamepadButton::DpadDown, "dpad_down", "D-Pad Down", KeyboardAction::QuickItemWheel},
    {GamepadButton::DpadLeft, "dpad_left", "D-Pad Left", KeyboardAction::ScrollPopup},
    {GamepadButton::DpadRight, "dpad_right", "D-Pad Right", KeyboardAction::MapBook},
}};

// While Back is held: the keys that have no button of their own. Same labels as the play table, different targets.
const std::array<GamepadButtonDefinition, GamepadButtonCount> GamepadLayerButtons = {{
    {GamepadButton::South, "layer_a", "A", KeyboardAction::QuickRef},
    {GamepadButton::East, "layer_b", "B", KeyboardAction::History},
    {GamepadButton::West, "layer_x", "X", KeyboardAction::GatherLoot},
    {GamepadButton::North, "layer_y", "Y", KeyboardAction::Yell},
    {GamepadButton::LeftShoulder, "layer_lb", "LB", KeyboardAction::QuickLoad},
    {GamepadButton::RightShoulder, "layer_rb", "RB", KeyboardAction::QuickSave},
    {GamepadButton::LeftTrigger, "layer_lt", "LT", KeyboardAction::CursorMode},
    {GamepadButton::RightTrigger, "layer_rt", "RT", KeyboardAction::DoubleSpeed},
    {GamepadButton::Start, "layer_start", "Start", KeyboardAction::Statistics},
    // The layer key itself: held, it opens the layer, and it has no action inside it.
    {GamepadButton::Back, "layer_back", "Back", GamepadUnboundAction},
    {GamepadButton::LeftStick, "layer_l3", "L3", KeyboardAction::AutoWalk},
    {GamepadButton::RightStick, "layer_r3", "R3", KeyboardAction::CenterView},
    {GamepadButton::DpadUp, "layer_dpad_up", "D-Pad Up", KeyboardAction::FlyUp},
    {GamepadButton::DpadDown, "layer_dpad_down", "D-Pad Down", KeyboardAction::FlyDown},
    {GamepadButton::DpadLeft, "layer_dpad_left", "D-Pad Left", KeyboardAction::Land},
    {GamepadButton::DpadRight, "layer_dpad_right", "D-Pad Right", KeyboardAction::AlwaysRun},
}};

std::string normalizeActionName(const std::string &value)
{
    std::string result;
    result.reserve(value.size());

    for (char character : value)
    {
        if (character == ' ' || character == '-' || character == '_')
        {
            continue;
        }

        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }

    return result;
}

float axisToFloat(int16_t value)
{
    return value < 0 ? static_cast<float>(value) / 32768.0f : static_cast<float>(value) / 32767.0f;
}

// Rescales an axis so the deadzone edge reads as 0 and full deflection as 1.
float applyDeadzone(float value, float deadzone)
{
    const float magnitude = std::fabs(value);

    if (magnitude <= deadzone)
    {
        return 0.0f;
    }

    const float range = 1.0f - deadzone;
    const float scaled = range > 0.0f ? (magnitude - deadzone) / range : 1.0f;
    return std::copysign(std::min(scaled, 1.0f), value);
}

bool sdlButtonToGamepadButton(int sdlButton, GamepadButton &result)
{
    switch (sdlButton)
    {
#if defined(OPENYAMM_SWITCH)
    // OpenYAMM assigns actions to Xbox-style face-button positions. SDL is asked for positional button labels on
    // Switch, where the console's A sits at the east position and B at the south position. Swap the two diamonds so
    // the console's A keeps the "primary action" role and B keeps the "secondary action" role.
    case SDL_GAMEPAD_BUTTON_SOUTH: result = GamepadButton::East; return true;
    case SDL_GAMEPAD_BUTTON_EAST: result = GamepadButton::South; return true;
    case SDL_GAMEPAD_BUTTON_WEST: result = GamepadButton::North; return true;
    case SDL_GAMEPAD_BUTTON_NORTH: result = GamepadButton::West; return true;
#else
    case SDL_GAMEPAD_BUTTON_SOUTH: result = GamepadButton::South; return true;
    case SDL_GAMEPAD_BUTTON_EAST: result = GamepadButton::East; return true;
    case SDL_GAMEPAD_BUTTON_WEST: result = GamepadButton::West; return true;
    case SDL_GAMEPAD_BUTTON_NORTH: result = GamepadButton::North; return true;
#endif
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: result = GamepadButton::LeftShoulder; return true;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: result = GamepadButton::RightShoulder; return true;
    case SDL_GAMEPAD_BUTTON_START: result = GamepadButton::Start; return true;
    case SDL_GAMEPAD_BUTTON_BACK: result = GamepadButton::Back; return true;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: result = GamepadButton::LeftStick; return true;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: result = GamepadButton::RightStick; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: result = GamepadButton::DpadUp; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: result = GamepadButton::DpadDown; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: result = GamepadButton::DpadLeft; return true;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: result = GamepadButton::DpadRight; return true;
    default: return false;
    }
}
} // namespace

size_t gamepadButtonIndex(GamepadButton button)
{
    return static_cast<size_t>(button);
}

const std::array<GamepadButtonDefinition, GamepadButtonCount> &gamepadButtonDefinitions()
{
    return GamepadButtons;
}

std::array<KeyboardAction, GamepadButtonCount> createDefaultGamepadActions()
{
    std::array<KeyboardAction, GamepadButtonCount> actions = {};
    actions.fill(GamepadUnboundAction);

    for (const GamepadButtonDefinition &definition : GamepadButtons)
    {
        actions[gamepadButtonIndex(definition.button)] = definition.defaultAction;
    }

    return actions;
}

const std::array<GamepadButtonDefinition, GamepadButtonCount> &gamepadLayerButtonDefinitions()
{
    return GamepadLayerButtons;
}

std::array<KeyboardAction, GamepadButtonCount> createDefaultGamepadLayerActions()
{
    std::array<KeyboardAction, GamepadButtonCount> actions = {};
    actions.fill(GamepadUnboundAction);

    for (const GamepadButtonDefinition &definition : GamepadLayerButtons)
    {
        actions[gamepadButtonIndex(definition.button)] = definition.defaultAction;
    }

    return actions;
}

KeyboardAction parseGamepadActionName(const std::string &name)
{
    const std::string normalized = normalizeActionName(name);

    if (normalized.empty() || normalized == "none" || normalized == "unbound")
    {
        return GamepadUnboundAction;
    }

    if (normalized == "menu" || normalized == "escape")
    {
        return GamepadMenuAction;
    }

    for (const KeyboardBindingDefinition &definition : keyboardBindingDefinitions())
    {
        if (normalizeActionName(std::string(definition.iniKey)) == normalized
            || normalizeActionName(std::string(definition.label)) == normalized)
        {
            return definition.action;
        }
    }

    return GamepadUnboundAction;
}

std::string gamepadActionName(KeyboardAction action)
{
    if (action == GamepadUnboundAction)
    {
        return "none";
    }

    if (action == GamepadMenuAction)
    {
        return "menu";
    }

    return std::string(keyboardBindingDefinition(action).iniKey);
}

GamepadFrameResult mapGamepadFrame(
    const GamepadState &state,
    const GamepadSettings &settings,
    float deltaSeconds,
    bool cursorMode,
    bool layerActive,
    bool cancelOnEast,
    bool swallowEast,
    float cursorSensitivity)
{
    GamepadFrameResult result = {};

    if (!state.connected || !settings.enabled)
    {
        return result;
    }

    const float deadzone = std::clamp(settings.deadzone, 0.0f, 0.95f);
    const auto hold =
        [&result](KeyboardAction action)
        {
            if (action == GamepadMenuAction)
            {
                result.escapeHeld = true;
            }
            else if (action != GamepadUnboundAction)
            {
                result.actionHeld[keyboardActionIndex(action)] = true;
            }
        };

    const float moveX = applyDeadzone(state.leftX, deadzone);
    const float moveY = applyDeadzone(state.leftY, deadzone);

    // Outside a menu the left stick walks. Inside one it scrolls (below), so feeding the movement actions there only
    // walked the party behind an open inventory.
    if (!cursorMode)
    {
        if (moveY < 0.0f)
        {
            hold(KeyboardAction::Forward);
        }
        else if (moveY > 0.0f)
        {
            hold(KeyboardAction::Backward);
        }

        if (moveX < 0.0f)
        {
            hold(KeyboardAction::Left);
        }
        else if (moveX > 0.0f)
        {
            hold(KeyboardAction::Right);
        }
    }

    for (const GamepadButtonDefinition &definition : GamepadButtons)
    {
        if (!state.buttons[gamepadButtonIndex(definition.button)])
        {
            continue;
        }

        // Back is the layer key, and never an action of its own: the caller turns the release of a short press into
        // the inventory or Escape. Acting on the held state here is what made one press open the inventory and close
        // it again on every following frame, flipping the screen.
        if (definition.button == GamepadButton::Back)
        {
            continue;
        }

        if (layerActive)
        {
            hold(settings.layerAction(definition.button));
            continue;
        }

        // With a screen open, B is the console's cancel: the same Escape a right click and a Back tap already send.
        // Out in the 3D view, where there is nothing to cancel, it stays the jump button. The frame after the screen
        // closes, the same held button is swallowed rather than read as a jump: the press belonged to the cancel.
        if ((cancelOnEast || swallowEast) && definition.button == GamepadButton::East)
        {
            if (cancelOnEast)
            {
                result.escapeHeld = true;
            }

            continue;
        }

        if (cursorMode)
        {
            if (definition.button == GamepadButton::South)
            {
                result.cursorLeftHeld = true;
                continue;
            }

            if (definition.button == GamepadButton::East)
            {
                result.cursorRightHeld = true;
                continue;
            }

            // Menus hit-test the pointer, not the movement actions, so the D-pad has to move the cursor itself;
            // otherwise a menu can only be navigated with the right stick.
            const float cursorStep =
                GamepadCursorPixelsPerSecond * cursorSensitivity * std::max(deltaSeconds, 0.0f);

            switch (definition.button)
            {
            case GamepadButton::DpadLeft: result.cursorDeltaX -= cursorStep; continue;
            case GamepadButton::DpadRight: result.cursorDeltaX += cursorStep; continue;
            case GamepadButton::DpadUp: result.cursorDeltaY -= cursorStep; continue;
            case GamepadButton::DpadDown: result.cursorDeltaY += cursorStep; continue;
            default: break;
            }
        }

        hold(settings.action(definition.button));
    }

    result.movementActive =
        result.actionHeld[keyboardActionIndex(KeyboardAction::Forward)]
        || result.actionHeld[keyboardActionIndex(KeyboardAction::Backward)]
        || result.actionHeld[keyboardActionIndex(KeyboardAction::Left)]
        || result.actionHeld[keyboardActionIndex(KeyboardAction::Right)];

    const float deltaScale = std::max(deltaSeconds, 0.0f);
    const float rightX = applyDeadzone(state.rightX, deadzone);
    const float rightY = applyDeadzone(state.rightY, deadzone);
    // Half a deflection moves a third of the pixels a full one does: a menu button is 40 pixels wide and the stick's
    // linear response put the pointer past it before the player saw it move. The curve is the port's own; the look
    // stick keeps its linear response, where it is the camera that should follow the thumb.
    const auto shapeCursorAxis = [](float value)
    {
        const float magnitude = std::abs(value);
        return std::copysign(magnitude * std::sqrt(magnitude), value);
    };

    if (cursorMode)
    {
        const float cursorScale = GamepadCursorPixelsPerSecond * cursorSensitivity * deltaScale;
        // += keeps any D-pad step collected above.
        result.cursorDeltaX += shapeCursorAxis(rightX) * cursorScale;
        result.cursorDeltaY += shapeCursorAxis(rightY) * cursorScale;
        // The left stick scrolls instead of walking the pointer: it used to add to the same delta the right stick
        // fed, so both sticks did the same thing and a list could not be scrolled at all without a scrollbar. A
        // wheel step is a row, not a pixel, so it goes to the wheel the menus already read.
        result.cursorWheelRows -= moveY * GamepadWheelRowsPerSecond * std::max(deltaSeconds, 0.0f);
    }
    else
    {
        const float lookScale =
            GamepadLookPixelsPerSecond * std::max(settings.lookSensitivity, 0.0f) * deltaScale;
        result.lookDeltaX = rightX * lookScale;
        result.lookDeltaY = rightY * lookScale * (settings.invertLookY ? -1.0f : 1.0f);
    }

    return result;
}

bool isGamepadSdlEvent(const SDL_Event &event)
{
    return event.type == SDL_EVENT_GAMEPAD_ADDED
        || event.type == SDL_EVENT_GAMEPAD_REMOVED
        || event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN
        || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP
        || event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
}

GamepadInput::~GamepadInput()
{
    // The application object outlives EngineApplication::run(), which quits SDL on the way out. Closing a gamepad
    // after SDL_Quit is not valid, so only touch them while the gamepad subsystem is still up.
    if (SDL_WasInit(SDL_INIT_GAMEPAD))
    {
        closeAll();
    }
    else
    {
        m_gamepads.clear();
    }
}

void GamepadInput::handleSdlEvent(const SDL_Event &event)
{
    switch (event.type)
    {
    case SDL_EVENT_GAMEPAD_ADDED:
        openGamepad(event.gdevice.which);
        return;

    case SDL_EVENT_GAMEPAD_REMOVED:
        closeGamepad(event.gdevice.which);
        return;

    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
    {
        if (!acceptsPadEvent(event.gbutton.which, event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN))
        {
            return;
        }

        GamepadButton button = GamepadButton::South;

        if (sdlButtonToGamepadButton(event.gbutton.button, button))
        {
            const size_t index = gamepadButtonIndex(button);

            if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
            {
                const uint64_t nowNanoseconds = SDL_GetTicksNS();

                // A contact that closes, opens and closes again within the debounce is one press: taking the repeat
                // as a second edge fires the action twice, which is what a menu item or an attack did on a stick
                // click. The held state is already true, so the frame still sees the button down.
                if (m_state.buttons[index]
                    || (m_lastButtonDownNanoseconds[index] != 0
                        && nowNanoseconds - m_lastButtonDownNanoseconds[index] < GamepadButtonDebounceNanoseconds))
                {
                    return;
                }

                m_lastButtonDownNanoseconds[index] = nowNanoseconds;
            }

            m_state.connected = true;
            m_state.buttons[index] = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        }

        return;
    }

    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    {
        const float value = axisToFloat(event.gaxis.value);

        // Rest is zero on every axis, triggers included, so a stick sitting at centre cannot claim the state.
        if (!acceptsPadEvent(event.gaxis.which, std::fabs(value) > 0.15f))
        {
            return;
        }

        m_state.connected = true;

        switch (event.gaxis.axis)
        {
        case SDL_GAMEPAD_AXIS_LEFTX: m_state.leftX = value; break;
        case SDL_GAMEPAD_AXIS_LEFTY: m_state.leftY = value; break;
        case SDL_GAMEPAD_AXIS_RIGHTX: m_state.rightX = value; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: m_state.rightY = value; break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
            m_state.buttons[gamepadButtonIndex(GamepadButton::LeftTrigger)] = value >= GamepadTriggerPressThreshold;
            break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
            m_state.buttons[gamepadButtonIndex(GamepadButton::RightTrigger)] = value >= GamepadTriggerPressThreshold;
            break;
        default: break;
        }

        return;
    }

    default:
        return;
    }
}

const GamepadState &GamepadInput::state() const
{
    return m_state;
}

void GamepadInput::pruneIdleGamepads()
{
    if (m_activePad == 0 || m_gamepads.size() <= 1)
    {
        return;
    }

    for (auto it = m_gamepads.begin(); it != m_gamepads.end();)
    {
        if (it->first == m_activePad)
        {
            ++it;
            continue;
        }

        SDL_CloseGamepad(it->second);
        it = m_gamepads.erase(it);
    }
}

// Switch enumerates one gamepad slot per player -- eight of them -- and every slot answers to the same
// "Switch Controller" name, so they all get opened. They do not agree with each other: a slot that nobody is
// holding still reports its own idea of "that button is up", and writing that into the shared state flips a
// pressed button back and forth, which the game reads as one press after another. Only the pad that has
// actually delivered input may write the state; the rest stay open and are ignored until it goes away.
//
// `claims` is false for a release or a stick that is at rest: an unused slot reports those too, and letting one of
// them claim the state would hand the pad to a slot nobody is touching and silence the real one for good.
bool GamepadInput::acceptsPadEvent(SDL_JoystickID id, bool claims)
{
    if (m_activePad == 0)
    {
        if (!claims)
        {
            return false;
        }

        m_activePad = id;
        return true;
    }

    return m_activePad == id;
}

void GamepadInput::openGamepad(SDL_JoystickID id)
{
    for (const auto &[openId, pGamepad] : m_gamepads)
    {
        if (openId == id)
        {
            return;
        }
    }

    SDL_Gamepad *pGamepad = SDL_OpenGamepad(id);

    if (pGamepad == nullptr)
    {
        std::cerr << "GamepadInput: failed to open gamepad " << id << ": " << SDL_GetError() << '\n';
        return;
    }

    const char *pName = SDL_GetGamepadName(pGamepad);
    std::cout << "GamepadInput: opened gamepad " << id << " (" << (pName != nullptr ? pName : "unknown") << ")"
              << std::endl;
    m_gamepads.emplace_back(id, pGamepad);
    m_state.connected = true;
}

void GamepadInput::closeGamepad(SDL_JoystickID id)
{
    const auto it = std::find_if(
        m_gamepads.begin(),
        m_gamepads.end(),
        [id](const auto &entry) { return entry.first == id; });

    if (it == m_gamepads.end())
    {
        return;
    }

    SDL_CloseGamepad(it->second);
    m_gamepads.erase(it);

    if (m_activePad == id)
    {
        // The pad that owned the state is gone; the next one to report input takes over, and the old pad's last
        // frame must not stay behind as a held button.
        m_activePad = 0;
        m_state = {};
    }

    if (m_gamepads.empty())
    {
        // Drop any held state so a yanked pad does not leave the party walking.
        m_state = {};
    }
}

void GamepadInput::closeAll()
{
    for (auto &[id, pGamepad] : m_gamepads)
    {
        SDL_CloseGamepad(pGamepad);
    }

    m_gamepads.clear();
    m_activePad = 0;
    m_state = {};
}
} // namespace OpenYAMM::Game
