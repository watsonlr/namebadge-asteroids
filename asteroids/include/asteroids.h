/**
 * @file asteroids.h
 * @brief Retro vector Asteroids game for the BYUI eBadge V4.
 *
 * Controls:
 *   Left  / Right — rotate ship
 *   Up            — thrust
 *   B             — fire bullet
 *   B (title / game-over screen) — return to caller
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run the Asteroids game.
 *
 * Blocks until the player chooses to exit (B on the title or game-over
 * screen).  Restores the display to a known state (black fill) before
 * returning so the caller can redraw its own UI.
 */
void asteroids_run(void);

#ifdef __cplusplus
}
#endif
