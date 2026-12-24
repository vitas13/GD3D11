#pragma once

#include <string>

namespace ScriptSteps {
    void Tick();
    void ForgetWorld();
    std::string CheckWaypointSearch( int every );
}
