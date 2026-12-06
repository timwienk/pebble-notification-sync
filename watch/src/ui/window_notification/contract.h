#pragma once
#include <pebble.h>

/**
 * Closes the app like a PebbleOS notification pop-up: the screen contracts into a dot, then the phone is asked to
 * close it (packet 8). Round watches close straight away. Calls while it plays are ignored.
 */
void contract_and_close(void);
