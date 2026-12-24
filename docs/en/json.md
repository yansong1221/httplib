# JSON Utilities

> Back to [README](../../README.md)


JSON field-name customization is a **standalone module** (`#include <httplib/json.hpp>`, namespace `httplib::json`) that does not depend on the database. The shared `HTTPLIB_DTO` describes and registers the type, the shared `HTTPLIB_DTO_ALIAS` binds a member name, `HTTPLIB_DTO_COLUMN` declares member participation flags, and `value_from` / `value_to` apply aliases and flags; all other conversion still delegates to Boost.JSON (the names follow Boost.JSON's `value_from` / `value_to` order so the two are drop-in interchangeable):

```cpp
#include <httplib/json.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
};
// Equivalent to BOOST_DESCRIBE_STRUCT(user, (), (id, name)) + registration; omitting it is a compile error
HTTPLIB_DTO(user, (), (id, name))

// Field aliases: written in the type's namespace, same place as HTTPLIB_DTO
// No scope = shared by the database column name, the JSON field name and the query key
HTTPLIB_DTO_ALIAS(user, name, "user_name")
// To rename only the JSON field, pass a scope; the database still reads user_id
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)
HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)
// Member participation flag: do not emit on value_from / ignore and keep default on value_to
HTTPLIB_DTO_COLUMN(user, name, httplib::json::skip_write)

auto jv = httplib::json::value_from(u);          // {"userId":...}
user u2 = httplib::json::value_to<user>(jv);     // read back via aliases and flags
```

Rules and edge cases:

- Only `httplib::json::value_from` / `value_to` consult it; calling `boost::json::value_from` / `value_to` directly still uses member names.
- `httplib::json::try_value_to<T>(jv)` mirrors `boost::json::try_value_to` and returns `boost::system::result<T>`; `value_to` is a thin throwing wrapper over it (throwing `boost::system::system_error` on failure).
- Request/response reflection helpers: `resp.set_json_content(dto)` and `client::request::set_json_body(dto)` serialize with `value_from`; on the read side, `req.as_json<T>()` / `req.try_as_json<T>()`, `co_await req.read_json<T>()` (with an `error_code&` overload) and `client::response`'s `as_json<T>()` / `try_as_json<T>()` / `read_json<T>()` apply the same aliases and flags. `try_*` only puts conversion failures into the `result`; failing to read an already-materialized body still throws `body_error` as documented for `as_*`.
- Only `httplib::dto::json` aliases are visible here (falling back to the general alias, then the member name), so a database column name and a query key may use different names. Members without an alias fall back to the member name, so alias only the ones that differ; only public data members participate.
- `T` may be a described type or a described enum itself, or an optional-like type (`std::optional` / `boost::optional` etc.) / sequence container / raw array / string-keyed map / `pair` / `tuple` / variant-like whose leaf is a described type or described enum (e.g. `value_from(users)` serializes a `vector<user>` directly, and `value_from(color::green)` serializes a standalone enum).
- `HTTPLIB_DTO(type, bases, members)` expands to `BOOST_DESCRIBE_STRUCT` plus the registration and **must be written in the namespace that declares the type** (global scope for global types); when the type can only be described with `BOOST_DESCRIBE_CLASS`, register it separately with `HTTPLIB_DTO_REGISTER(type)`. The database's whole-row mapping **shares this registration**.
- `HTTPLIB_DTO_ALIAS(type, member, "name"[, scope])` expands to a `constexpr` `httplib_dto_alias(...)` overload and is written **in the namespace that declares the type**; a misplaced alias is a `static_assert` failure, not a silent fallback to the member name. The name must be a string literal. One member may carry several aliases (a general one plus one per scope); writing the same scope twice is a redefinition.
- Every type that takes part in the mapping (including nested DTO types) must first be **registered**; the registration, aliases and participation flags must live in a **header visible to every translation unit that uses `value_from` / `value_to`** (usually the type's own declaration). A missing registration is a **compile-time `static_assert`**, never a silent fallback to member names - this ODR guard turns "the alias is visible in some TUs only" from silent undefined behavior into a compile error. Writing `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_COLUMN` without registering the type is a compile error too. When the whole type tree has no (JSON-scoped) aliases and no participation flag for that direction the adapters pass through without a copy, but the registration check is **not** skipped.
- Inherited public members are covered too (describe the base and list it in the derived type). An alias is keyed by the **class that declares the member plus the member pointer and the scope**: a base-class alias applies to derived types, but a derived type **cannot** give an inherited member a different alias in the same scope (it is the same key, so writing it again is a redefinition); it may add a scope the base did not bind.
- **Aliases apply recursively**, following Boost.JSON's own conversion model: nested described types / described enums, optional-like types (`is_optional_like`, e.g. `std::optional` / `boost::optional`), sequence-like containers and raw arrays (`is_sequence_like`, e.g. `vector` / `array` / `deque` / `list` / `set` / custom containers / `T[N]`), string-keyed maps (`is_map_like`, e.g. `map` / `unordered_map`) and tuple-like types (`pair` / `tuple`), in any nesting; an empty `optional` (JSON `null`) stops the recursion and map **keys are data** (never renamed).
- Aliases do not descend into variant-like types (`std::variant` / `boost::variant2::variant`; JSON carries no branch tag) or types with a custom `tag_invoke` conversion (whose keys may not be member names); both are passed through with Boost.JSON's original behavior, without aliases or `HTTPLIB_ENUM_NUMERIC` rewriting. A variant-like type may be used directly as the top-level type or as a member; a custom `tag_invoke` type is only accepted as a member of a described type (the top-level `httplib::json::value_from` / `value_to` accept only the types listed above -- call `boost::json::value_from` / `value_to` directly for a standalone `tag_invoke` type).
- Enums (as DTO members, standalone values or container elements) must first be described with `HTTPLIB_ENUM(enum-type, enumerators)` (or `HTTPLIB_NESTED_ENUM` for an enum nested in a class; written in the enum's namespace / class body and visible to every translation unit using the DTO), otherwise conversion is a compile-time error. Using `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM` (or `BOOST_DEFINE_ENUM*`) directly is not registered with httplib and is rejected by a `static_assert` as well; an optional `HTTPLIB_ENUM_ALIAS(enum-type, enumerator, "alias"[, scope])` binds a text alias (omitting the scope shares it across all three adapters, `httplib::dto::json` overrides only JSON). Known enumerators serialize to their alias (or enumerator name without one) string and unmatched values fall back to the underlying integer; reading accepts both the alias and the original enumerator name string (alias first; an unknown name or non-string is an error). `HTTPLIB_ENUM_NUMERIC(enum-type[, scope])` switches that scope to numeric mode: writes use the underlying integer and reads accept only integers matching a described enumerator (enumerator name text, fractions and unknown numbers are errors); it conflicts with a text alias in the same scope (compile-time error). For an enum member marked `skip_read`, its `T{}` default should correspond to a described enumerator (otherwise the default serializes as an integer and reading it back fails).
- Aliases are bound per type, so a **template type must be aliased per instantiation** (`HTTPLIB_DTO_ALIAS(box<int>, value, "v")`).
- Within one scope an alias must not collide with another member's name or alias - that is a **compile-time error whose diagnostic names the colliding member** (e.g. `dto_alias_conflicts_with_another_field<&app::user::id>`), instead of silently overwriting data; key order is also not guaranteed to match declaration order. The check is per scope: a collision that only exists for the database or query scope does not affect JSON.
- **Member participation flags** (`HTTPLIB_DTO_COLUMN`, enum `httplib::json::column`, written in the same place as `HTTPLIB_DTO`): `httplib::json::skip_write` makes `value_from` omit the member (and its alias key), while `httplib::json::skip_read` makes `value_to` ignore the field in the input (both alias and member name) and keep the member's `T{}` default -- a missing field no longer triggers Boost.JSON's missing-field error (the adapter fills in the default before handing off to Boost.JSON); combine with `|`. The direction convention is "read = into DTO, write = out of DTO", and the flag enum type scopes declarations separately from db / query flags. Nested described types, containers and aliases recurse through the same logic. If every member is skipped, `value_from` outputs an empty object and `value_to` returns a default DTO (input must still be an object), with no error.
- `value_to` takes whatever shape `T` expects (object / array / `null`), accepts both the alias and the member name (**alias wins**), and otherwise follows Boost.JSON's missing-field rules (except `skip_read` members: they do not need to be present).
- Renaming needs a mutable copy: `value_to(value const&)` deep-copies the whole JSON tree **for types that actually have aliases or `skip_read` in that direction** (a tree needing no rewrite is passed through untouched). When you own the value, call `value_to<T>(std::move(jv))` to rewrite in place and skip that copy (a 1 MB aliased payload measured ~3.8x down to ~1.7x the cost of `boost::json::value_to`).
