// Command layer: every command is a plain function taking a CmdCtx. Arity
// follows the Redis convention: n > 0 means exactly n arguments (counting the
// command name), n < 0 means at least -n.
#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../proto/resp.h"
#include "../server.h"

namespace mnemo {

struct CmdCtx {
  Server& srv;
  Client& cl;
  Db& db;
  std::string& out;
  const std::vector<std::string_view>& argv;
  i64 now;  // cached wall clock (ms) for this event-loop iteration

  std::size_t argc() const { return argv.size(); }
  std::string_view operator[](std::size_t i) const { return argv[i]; }
};

using CmdFn = void (*)(CmdCtx&);

struct Command {
  const char* name;  // lower-case, must outlive the table (string literal)
  int arity;
  CmdFn fn;
  bool allow_unauthed;
};

class CommandTable {
 public:
  void add(const char* name, int arity, CmdFn fn, bool allow_unauthed = false) {
    map_[name] = Command{name, arity, fn, allow_unauthed};
  }
  const Command* find(std::string_view lower_name) const {
    auto it = map_.find(lower_name);
    return it == map_.end() ? nullptr : &it->second;
  }
  std::size_t size() const { return map_.size(); }

 private:
  std::unordered_map<std::string_view, Command> map_;
};

const CommandTable& command_table();

void register_string_commands(CommandTable& t);
void register_key_commands(CommandTable& t);
void register_list_commands(CommandTable& t);
void register_hash_commands(CommandTable& t);
void register_zset_commands(CommandTable& t);
void register_server_commands(CommandTable& t);

// Shared error strings.
inline constexpr const char* kErrWrongType =
    "WRONGTYPE Operation against a key holding the wrong kind of value";
inline constexpr const char* kErrNotInt = "ERR value is not an integer or out of range";
inline constexpr const char* kErrNotFloat = "ERR value is not a valid float";
inline constexpr const char* kErrSyntax = "ERR syntax error";

}  // namespace mnemo
