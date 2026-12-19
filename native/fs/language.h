// The language object (language.cpp) as the gamemode scan uses it.
#pragma once

namespace g64fs {

// Loads the phrases of the current language again (stock slot 2 of the language object); nothing happens before a language was set.
void reapplyLanguage();

}   // namespace g64fs
