// What must not compile, one case per block: see run.py. A case names the message it
// is to fail with, or ok where the rule has to let it through.

#include <array>
#include <string>

#include "sc/ecs/save.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/io/codec.hpp"

using namespace sc::ecs;

namespace {

  struct Old {
    float x;
    int hp;
    int gone;
  };
  struct Now {
    float x;
    int hp;
    int added = 1;
  };
  struct Renamed {
    float x;
    int maxHealth;
    int gone;
  };
  struct OtherType {
    float x;
    float hp;
    int gone;
  };
  struct InnerOld {
    float a;
    float gone;
  };
  struct InnerLost {
    float a;
    float added = 1.0f;
  };
  struct InnerKept {
    float a;
    float gone;
    float added = 1.0f;
  };
  struct OuterOld {
    InnerOld inner;
  };
  struct OuterLost {
    InnerLost inner;
  };
  struct OuterKept {
    InnerKept inner;
  };
  struct WithPointer {
    float x;
    int *p;
  };
  struct NestedPointer {
    WithPointer inner;
  };
  struct PointerArray {
    int *p[2];
  };
  struct PointerStdArray {
    std::array<int *, 2> p;
  };
  class NotAggregate {
  public:
    NotAggregate() = default;
    float x = 0.0f;
  };
  struct WithStdArray {
    std::array<float, 3> values;
  };

  [[maybe_unused]] SaveSchema makeSchema() { return {}; }

  [[maybe_unused]] void cases(SaveSchema &schema) {
// CASE ok | ok
#ifdef CASE_ok
    schema.reflect<Now>("a", 2).migrateByName<Old>(1, drop<"gone">);
    schema.reflect<OuterKept>("b", 2).migrateByName<OuterOld>(1);
    schema.reflect<WithStdArray>("c", 1);
    schema.bytes<WithPointer>("d", 1);
    const WorldSaver saver{schema, sc::io::defaultCodec()};
#endif
// CASE lost | a member of the old type would be lost
#ifdef CASE_lost
    schema.reflect<Now>("a", 2).migrateByName<Old>(1);
#endif
// CASE renamed | a member of the old type would be lost
#ifdef CASE_renamed
    schema.reflect<Renamed>("a", 2).migrateByName<Old>(1);
#endif
// CASE drop_unknown | drop of a member the old type does not have
#ifdef CASE_drop_unknown
    schema.reflect<Now>("a", 2).migrateByName<Old>(1, drop<"gone">, drop<"nope">);
#endif
// CASE drop_kept | drop of a member the type still has
#ifdef CASE_drop_kept
    schema.reflect<Now>("a", 2).migrateByName<Old>(1, drop<"gone">, drop<"hp">);
#endif
// CASE other_type | a member of the same name and another type needs a function
#ifdef CASE_other_type
    schema.reflect<OtherType>("a", 2).migrateByName<Old>(1);
#endif
// CASE nested_lost | a member inside a struct would be lost
#ifdef CASE_nested_lost
    schema.reflect<OuterLost>("a", 2).migrateByName<OuterOld>(1);
#endif
// CASE pointer | a pointer means nothing to a later run
#ifdef CASE_pointer
    schema.reflect<WithPointer>("a", 1);
#endif
// CASE pointer_nested | a pointer means nothing to a later run
#ifdef CASE_pointer_nested
    schema.reflect<NestedPointer>("a", 1);
#endif
// CASE pointer_array | a pointer means nothing to a later run
#ifdef CASE_pointer_array
    schema.reflect<PointerArray>("a", 1);
#endif
// CASE pointer_std_array | a pointer means nothing to a later run
#ifdef CASE_pointer_std_array
    schema.reflect<PointerStdArray>("a", 1);
#endif
// CASE global_pointer | a pointer means nothing to a later run
#ifdef CASE_global_pointer
    schema.global<WithPointer>("a", 1);
#endif
// CASE not_aggregate | reflect is for an aggregate of standard layout
#ifdef CASE_not_aggregate
    schema.reflect<NotAggregate>("a", 1);
#endif
// CASE temporary_schema | deleted
#ifdef CASE_temporary_schema
    const WorldSaver saver{makeSchema(), sc::io::defaultCodec()};
#endif
// CASE inherited_write | Inherited only reads
#ifdef CASE_inherited_write
    const Inherited<Now> inherited{*static_cast<World *>(nullptr)};
#endif
  }

} // namespace
