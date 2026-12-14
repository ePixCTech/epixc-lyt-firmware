#pragma once

#include <stdint.h>

bool pixcRestoreLastState();

void pixcFirstLook();

void pixcLastStateChanged();

void pixcLastStateLoop(bool hold);

bool pixcSetRestoreMode(const char* mode);
const char* pixcRestoreMode();
