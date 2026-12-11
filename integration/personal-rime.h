#pragma once

#include <string_view>
namespace rime {  class Schema; class Context; }
bool lunePersonalEnabled(rime::Schema *schema, rime::Context *context);
bool luneWasForecast(rime::Context *, std::string_view previous, std::string_view word);
