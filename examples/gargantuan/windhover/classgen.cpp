// Runs gargantuan's scripts/classgen.luau for one class declaration, on the
// Luau in vendor/ instead of the Seal runtime. Only the parts of Seal's @std
// library that the script uses are here, and files go where Windhover asks.
//
//   classgen <declaration.luau> <header.hpp> <source.cpp>
#include <lua.h>
#include <luacode.h>
#include <lualib.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace {

const char* kPrelude = R"luau(
local input, readfile, writefile, load = ...
local std = {}
local option = { aliases = function(self) return self end }
std["@std/args"] = {
	flag = function() return option end,
	parse = function()
		return { simple = function() return { flags = { force = true }, args = {} } end }
	end,
}
std["@std/fs"] = {
	readfile = readfile,
	writefile = writefile,
	dir = {
		ensure = function() end,
		-- The folder looks as if it held this step's declaration only.
		from = function(folder)
			local name = string.match(input, "([^/\\]+)$")
			local here = string.sub(input, 1, -#name - 2) == folder
			local entry = { type = "File", name = name, path = input, metadata = function() return {} end }
			return { entries = function() return if here then { entry } else {} end }
		end,
	},
}
std["@std/fs/path"] = { join = function(...) return table.concat({ ... }, "/") end }
std["@std/luau"] = { eval = function(source, options) return load(source, options.name) end }
std["@std/process"] = { run = function() end } -- only clang-format
std["@std/str"] = { trim = function(s) return (string.match(s, "^%s*(.-)%s*$")) end }

local loaded = {}
function require(name)
	if std[name] then return std[name] end
	local path = string.gsub(string.gsub(name, "^@scripts/", "scripts/libs/"), "^%./", "scripts/libs/") .. ".luau"
	if loaded[path] == nil then loaded[path] = load(readfile(path), path) end
	return loaded[path]
end
load(readfile("scripts/classgen.luau"), "scripts/classgen.luau")
)luau";

std::string gHeader, gSource;
int gWritten = 0;

int readFile(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    std::ifstream in(path, std::ios::binary);
    if (!in) luaL_error(L, "cannot read %s", path);
    const std::string text((std::istreambuf_iterator<char>(in)), {});
    lua_pushlstring(L, text.data(), text.size());
    return 1;
}

int writeFile(lua_State* L) {
    const std::string path = luaL_checkstring(L, 1);
    std::size_t size = 0;
    const char* text = luaL_checklstring(L, 2, &size);
    std::ofstream out(path.ends_with(".hpp") ? gHeader : gSource, std::ios::binary);
    out.write(text, static_cast<std::streamsize>(size));
    if (size && text[size - 1] != '\n') out << '\n';  // clang-format does this in the original
    out.close();
    if (!out) luaL_error(L, "cannot write the output of %s", path.c_str());
    ++gWritten;
    return 0;
}

// Compiles `source`; leaves the function, or an error message, on the stack.
bool compile(lua_State* L, const char* source, std::size_t size, const char* name) {
    std::size_t bytes = 0;
    char* code = luau_compile(source, size, nullptr, &bytes);
    const bool ok = luau_load(L, (std::string("=") + name).c_str(), code, bytes, 0) == 0;
    std::free(code);
    return ok;
}

// load(source, name): runs a chunk and returns its first result.
int load(lua_State* L) {
    std::size_t size = 0;
    const char* source = luaL_checklstring(L, 1, &size);
    if (!compile(L, source, size, luaL_checkstring(L, 2))) lua_error(L);
    lua_call(L, 0, 1);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: classgen <declaration.luau> <header.hpp> <source.cpp>\n");
        return 2;
    }
    std::string input = argv[1];
    for (char& c : input)
        if (c == '\\') c = '/';
    gHeader = argv[2];
    gSource = argv[3];
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    bool ok = compile(L, kPrelude, std::string(kPrelude).size(), "classgen");
    if (ok) {
        lua_pushlstring(L, input.data(), input.size());
        lua_pushcfunction(L, readFile, "readfile");
        lua_pushcfunction(L, writeFile, "writefile");
        lua_pushcfunction(L, load, "load");
        ok = lua_pcall(L, 4, 0, 0) == 0;
    }
    if (!ok) std::fprintf(stderr, "classgen: %s\n", lua_tostring(L, -1));
    else if (gWritten != 2) std::fprintf(stderr, "classgen: %s wrote %d files, expected 2\n", input.c_str(), gWritten);
    lua_close(L);
    return ok && gWritten == 2 ? 0 : 1;
}
