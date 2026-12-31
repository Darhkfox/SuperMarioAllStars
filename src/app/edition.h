// Which app this is: Super Mario All-Stars (Super Mario World beside it, from
// its own ROM, when turned on), or Super Mario World on its own (the
// SuperMarioWorld target, built with SMAS_SMW_ONLY: its card alone in the
// launcher, no All-Stars ROM looked for, its own settings file).
#pragma once

#ifdef SMAS_SMW_ONLY
constexpr bool kSmwOnly = true;
#else
constexpr bool kSmwOnly = false;
#endif
