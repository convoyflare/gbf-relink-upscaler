// Menu languages. Present thread only. With English active every function returns its argument.
#pragma once
#include "lang_core.h"
#include <vector>
#define N_(s) s                                   // marks a string for tools\lang_tool.py that is translated later
struct LangInfo { std::string code, name, english, font; int machine = 0, total = 0; };
const std::vector<LangInfo>& Lang_List();         // languages built in or found next to the mod (read once, on first use)
bool  Lang_Load(const char* code);                // "en" always works; false = unknown (English stays)
bool  Lang_On();                                  // a language other than English is active
const LangInfo* Lang_Current();                   // nullptr = English
int   Lang_CountMissing(bool (*has)(unsigned c, void* u), void* u, int* total); // characters the font lacks
const char* T(const char* en);                    // plain text: never pass it as a format
const char* Tc(const char* ctx, const char* en);  // plain text with a context
const char* TF(const char* en);                   // printf format: the translation only if its specifiers are the same
const char* TL(const char* en);                   // ImGui label: "translation###English", the same id as the English label
std::string TStatus(const char* en);              // finished status line

