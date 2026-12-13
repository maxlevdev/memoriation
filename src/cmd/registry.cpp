#include "command.h"

namespace mnemo {

const CommandTable& command_table() {
  static const CommandTable table = [] {
    CommandTable t;
    register_string_commands(t);
    register_key_commands(t);
    register_list_commands(t);
    register_hash_commands(t);
    register_zset_commands(t);
    register_server_commands(t);
    return t;
  }();
  return table;
}

}  // namespace mnemo
