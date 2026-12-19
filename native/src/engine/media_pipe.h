#pragma once

#include "core/os.h"
#include "tela/engine.h"

#include <span>

namespace tela::engine {

void pipe_clips(const os::Process& proc, std::span<const tela_outputs> clips, double fps);

}
