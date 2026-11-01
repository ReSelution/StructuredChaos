// What must not compile, one case per block: see run.py. A case names the message it
// is to fail with, or ok where the rule has to let it through.

#include <array>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "sc/ecs/prefab.hpp"
#include "sc/ecs/save.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/io/codec.hpp"

using namespace sc::ecs;

namespace {
  class Named;
  class Meant;
} // namespace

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

  struct WithMap {
    std::string name;
    std::map<int, int> table;
  };
  struct StringAndPointer {
    std::string name;
    int *p;
  };
  struct WithBools {
    std::string name;
    std::vector<bool> flags;
  };

  class Opaque {
  public:
    Opaque() = default;
    float x = 0.0f;
    float y = 0.0f;
  };
  class Named {
  public:
    Named() = default;
    float x = 0.0f;
  };
  class Meant {
  public:
    Meant() = default;
    float x = 0.0f;
  };
  struct WithOpaque {
    int count;
    Opaque position;
  };
  struct WithOpaqueArray {
    std::array<Opaque, 2> positions;
  };
  struct WithOpaqueGenerated {
    std::string name;
    Opaque position;
  };
  struct WithNamed {
    int count;
    Named position;
  };
  struct WithMeant {
    int count;
    Meant position;
  };

  [[maybe_unused]] SaveSchema makeSchema() { return {}; }

} // namespace

template<>
struct sc::ecs::ReflectedMembers<Named> {
  static constexpr std::tuple MEMBERS{&Named::x};
};
template<>
inline constexpr bool sc::ecs::reflectOnlySize<Meant> = true;

namespace {

  [[maybe_unused]] void cases(SaveSchema &schema) {
// CASE ok | ok
#ifdef CASE_ok
    schema.reflect<Now>("a", 2).migrateByName<Old>(1, drop<"gone">);
    schema.reflect<OuterKept>("b", 2).migrateByName<OuterOld>(1);
    schema.reflect<WithStdArray>("c", 1);
    schema.bytes<WithPointer>("d", 1);
    schema.reflect<WithNamed>("e", 1);
    schema.reflect<WithMeant>("f", 1);
    const WorldSaver saver{schema, sc::io::defaultCodec()};
#endif
// CASE opaque_member | warn: reflect sees only the size of this member
#ifdef CASE_opaque_member
    schema.reflect<WithOpaque>("a", 1);
#endif
// CASE opaque_array | warn: reflect sees only the size of this member
#ifdef CASE_opaque_array
    schema.reflect<WithOpaqueArray>("a", 1);
#endif
// CASE opaque_generated | warn: reflect sees only the size of this member
#ifdef CASE_opaque_generated
    schema.reflect<WithOpaqueGenerated>("a", 1);
#endif
// CASE opaque_global | warn: reflect sees only the size of this member
#ifdef CASE_opaque_global
    schema.global<WithOpaque>("a", 1);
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
// CASE generated_unknown | no way to save this member by itself
#ifdef CASE_generated_unknown
    schema.reflect<WithMap>("a", 1);
#endif
// CASE generated_pointer | a pointer means nothing to a later run
#ifdef CASE_generated_pointer
    schema.reflect<StringAndPointer>("a", 1);
#endif
// CASE generated_bools | vector<bool> has no elements to save
#ifdef CASE_generated_bools
    schema.reflect<WithBools>("a", 1);
#endif
// CASE inherited_write | Inherited only reads
#ifdef CASE_inherited_write
    const Inherited<Now> inherited{*static_cast<World *>(nullptr)};
#endif
// CASE instantiate_related | name Relation in instantiate
#ifdef CASE_instantiate_related
    instantiate<Children>(*static_cast<World *>(nullptr), {}, {});
#endif
// CASE instantiate_const_entity | instantiate cannot change a const Entity
#ifdef CASE_instantiate_const_entity
    struct ConstHandle {
      const Entity link;
    };
    instantiate<ConstHandle>(*static_cast<World *>(nullptr), {}, {});
#endif
// CASE instantiate_unseen_entity | warn: reflect sees only the size of this member
#ifdef CASE_instantiate_unseen_entity
    class Hidden {
    public:
      explicit Hidden(Entity entity) : m_link(entity) {}
      [[nodiscard]] Entity link() const { return m_link; }

    private:
      Entity m_link;
    };
    instantiate<Hidden>(*static_cast<World *>(nullptr), {}, {});
#endif
  }

} // namespace
