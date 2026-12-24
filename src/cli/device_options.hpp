#pragma once

#include <CLI/CLI.hpp>
#include <memory>
#include <string>

namespace honor {

template<class Callback>
void choice_command(CLI::App& group, const char* name, const char* description,
                    std::vector<std::string> choices, Callback callback)
{
    auto* command = group.add_subcommand(name, description);
    auto value = std::make_shared<std::string>();
    command->add_option("value", *value)->required()->check(CLI::IsMember(choices));
    command->callback([value, callback] { callback(*value); });
}

template<class Callback>
void number_command(CLI::App& group, const char* name, const char* description,
                    int minimum, int maximum, Callback callback)
{
    auto* command = group.add_subcommand(name, description);
    auto value = std::make_shared<int>();
    command->add_option("value", *value)->required()->check(CLI::Range(minimum, maximum));
    command->callback([value, callback] { callback(*value); });
}

}
