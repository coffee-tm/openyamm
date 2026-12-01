#pragma once

// One switch for every line the Switch bring-up printed.
//
// The console has no terminal, so the way to see what a frame did was to write it to the log file and read the card
// afterwards: [stage] breadcrumbs through a map load, [tex] for every texture handed to the driver, [save] for each
// step of a save, [ime] for the console keyboard, [par]/[shader]/[prog] for the shader and worker-thread bring-up.
// Each one answered a question that is now answered - the game boots, loads a map, saves and reads the pad - and every
// line still costs a formatted write plus a flush to the SD card on a handheld that renders at 20 fps.
//
// So they are off. Flip this to 1 (or pass -DOPENYAMM_SWITCH_TRACE=1 to CMake) and the whole set comes back, which is
// what to do the next time a frame has to explain itself.
#ifndef OPENYAMM_SWITCH_TRACE
#define OPENYAMM_SWITCH_TRACE 0
#endif
