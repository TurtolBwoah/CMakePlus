# Header-only; usage comes from share/cps/greet.cps (no CMake config).
file(WRITE "${CURRENT_PACKAGES_DIR}/include/greet/greet.h" "#pragma once\ninline int greet_value() { return GREET_VALUE; }\n")
file(WRITE "${CURRENT_PACKAGES_DIR}/share/cps/greet.cps" [=[{
  "cps_version": "0.13.0",
  "name": "greet",
  "version": "0.1.0",
  "cps_path": "@prefix@/share/cps",
  "default_components": ["greet"],
  "components": {
    "greet": { "type": "interface", "includes": ["@prefix@/include"], "definitions": { "*": { "GREET_VALUE": "7" } } }
  }
}
]=])
file(WRITE "${CURRENT_PACKAGES_DIR}/share/${PORT}/copyright" "test")
set(VCPKG_POLICY_EMPTY_INCLUDE_FOLDER enabled)
