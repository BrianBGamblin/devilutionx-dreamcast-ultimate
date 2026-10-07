#include "controls/control_mode.hpp"

namespace devilution {

#ifdef __DREAMCAST__
// A console: the pad is the input device until a mouse or keyboard says otherwise, so the
// hand pointer is not drawn on the menus before the first button press.
ControlTypes ControlMode = ControlTypes::Gamepad;
ControlTypes ControlDevice = ControlTypes::Gamepad;
#else
ControlTypes ControlMode = ControlTypes::None;
ControlTypes ControlDevice = ControlTypes::None;
#endif

GamepadLayout GamepadType =
#if defined(DEVILUTIONX_GAMEPAD_TYPE)
    GamepadLayout::
        DEVILUTIONX_GAMEPAD_TYPE;
#else
    GamepadLayout::Generic;
#endif

} // namespace devilution
