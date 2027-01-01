#!/usr/bin/env python3
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def run(args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def quote_cmake(value):
    return '"' + str(value).replace("\\", "/").replace('"', '\\"') + '"'


def bridge_name(target):
    name = re.sub(r"[^A-Za-z0-9_]", "_", target).lower()
    digest = hashlib.sha1(target.encode()).hexdigest()[:8]
    return f"jbo_wrap_{name}_{digest}"


def write_hook(path):
    path.write_text(r'''
get_property(_jbo_wrap_installed GLOBAL PROPERTY JBO_WRAP_INSTALLED)
if(NOT _jbo_wrap_installed)
  set_property(GLOBAL PROPERTY JBO_WRAP_INSTALLED TRUE)
  file(WRITE "${JBO_WRAP_INFO}" "")
  function(_jbo_wrap_value value base out)
    if("${value}" MATCHES "^\\$<BUILD_INTERFACE:(.*)>$")
      set(value "${CMAKE_MATCH_1}")
    elseif("${value}" MATCHES "\\$<")
      set(${out} "" PARENT_SCOPE)
      return()
    endif()
    if(NOT IS_ABSOLUTE "${value}")
      get_filename_component(value "${value}" ABSOLUTE BASE_DIR "${base}")
    endif()
    set(${out} "${value}" PARENT_SCOPE)
  endfunction()
  function(_jbo_wrap_directory dir)
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
      get_target_property(_type "${_target}" TYPE)
      if(NOT _type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY)$")
        continue()
      endif()
      get_target_property(_source_dir "${_target}" SOURCE_DIR)
      string(MAKE_C_IDENTIFIER "jbo_wrap_${_target}" _bridge)
      string(TOLOWER "${_bridge}" _bridge)
      string(SHA256 _hash "${_target}")
      string(SUBSTRING "${_hash}" 0 8 _hash)
      string(APPEND _bridge "_${_hash}")
      file(APPEND "${JBO_WRAP_INFO}" "TARGET|${_target}|${_type}|${_source_dir}|${_bridge}\n")
      foreach(_prop SOURCES INCLUDE_DIRECTORIES INTERFACE_INCLUDE_DIRECTORIES LINK_LIBRARIES INTERFACE_LINK_LIBRARIES COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS COMPILE_OPTIONS)
        get_target_property(_values "${_target}" "${_prop}")
        if(_values AND NOT _values MATCHES "-NOTFOUND$")
          foreach(_value IN LISTS _values)
            if(_prop STREQUAL "SOURCES")
              _jbo_wrap_value("${_value}" "${_source_dir}" _resolved)
              if(_resolved STREQUAL "")
                continue()
              endif()
              file(APPEND "${JBO_WRAP_INFO}" "SOURCE|${_target}|${_resolved}\n")
            elseif(_prop MATCHES "INCLUDE_DIRECTORIES")
              _jbo_wrap_value("${_value}" "${_source_dir}" _resolved)
              if(_resolved STREQUAL "")
                continue()
              endif()
              file(APPEND "${JBO_WRAP_INFO}" "INCLUDE|${_target}|${_resolved}\n")
            elseif(_prop MATCHES "LINK_LIBRARIES")
              file(APPEND "${JBO_WRAP_INFO}" "LINK|${_target}|${_value}\n")
            elseif(_prop MATCHES "COMPILE_DEFINITIONS")
              file(APPEND "${JBO_WRAP_INFO}" "DEFINE|${_target}|${_value}\n")
            elseif(_prop STREQUAL "COMPILE_OPTIONS")
              file(APPEND "${JBO_WRAP_INFO}" "OPTION|${_target}|${_value}\n")
            endif()
          endforeach()
        endif()
      endforeach()
      if(JBO_WRAP_BUILD_BRIDGES AND EXISTS "${JBO_WRAP_OUT}/src/${_bridge}.c" AND NOT TARGET "${_bridge}")
        set_property(TARGET "${_target}" PROPERTY POSITION_INDEPENDENT_CODE ON)
        add_library("${_bridge}" SHARED "${JBO_WRAP_OUT}/src/${_bridge}.c")
        target_link_libraries("${_bridge}" PRIVATE "${_target}")
        get_target_property(_includes "${_target}" INCLUDE_DIRECTORIES)
        get_target_property(_iface_includes "${_target}" INTERFACE_INCLUDE_DIRECTORIES)
        if(_includes MATCHES "-NOTFOUND$")
          set(_includes "")
        endif()
        if(_iface_includes MATCHES "-NOTFOUND$")
          set(_iface_includes "")
        endif()
        foreach(_value IN LISTS _includes _iface_includes)
          _jbo_wrap_value("${_value}" "${_source_dir}" _resolved)
          if(_resolved)
            target_include_directories("${_bridge}" PRIVATE "${_resolved}")
          endif()
        endforeach()
        get_target_property(_defines "${_target}" COMPILE_DEFINITIONS)
        get_target_property(_iface_defines "${_target}" INTERFACE_COMPILE_DEFINITIONS)
        if(_defines MATCHES "-NOTFOUND$")
          set(_defines "")
        endif()
        if(_iface_defines MATCHES "-NOTFOUND$")
          set(_iface_defines "")
        endif()
        foreach(_value IN LISTS _defines _iface_defines)
          if(NOT _value MATCHES "\\$<")
            target_compile_definitions("${_bridge}" PRIVATE "${_value}")
          endif()
        endforeach()
        get_target_property(_options "${_target}" COMPILE_OPTIONS)
        if(_options MATCHES "-NOTFOUND$")
          set(_options "")
        endif()
        foreach(_value IN LISTS _options)
          if(NOT _value MATCHES "\\$<")
            target_compile_options("${_bridge}" PRIVATE "${_value}")
          endif()
        endforeach()
        file(GENERATE OUTPUT "${JBO_WRAP_OUT}/lib-${_bridge}-$<CONFIG>.path" CONTENT "$<TARGET_FILE:${_bridge}>")
      endif()
    endforeach()
    get_property(_children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_child IN LISTS _children)
      _jbo_wrap_directory("${_child}")
    endforeach()
  endfunction()
  function(_jbo_wrap_finish)
    _jbo_wrap_directory("${CMAKE_SOURCE_DIR}")
  endfunction()
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _jbo_wrap_finish)
endif()
'''.lstrip(), encoding="utf-8")


def target_headers(info, target, project):
    targets = {record[1] for record in info if record[0] == "TARGET"}
    visited = set()
    pending = [target]
    sources = []
    include_dirs = []
    while pending:
        name = pending.pop()
        if name in visited:
            continue
        visited.add(name)
        sources.extend(Path(record[2]) for record in info
                       if record[0] == "SOURCE" and record[1] == name)
        include_dirs.extend(Path(record[2]) for record in info
                            if record[0] == "INCLUDE" and record[1] == name)
        pending.extend(record[2] for record in info
                       if record[0] == "LINK" and record[1] == name and record[2] in targets)
    headers = {p.resolve() for p in sources if p.suffix.lower() in (".h", ".hh", ".hpp", ".hxx")}
    for directory in include_dirs:
        if not directory.is_dir():
            continue
        for root, dirs, files in os.walk(directory):
            depth = len(Path(root).relative_to(directory).parts)
            dirs[:] = [d for d in dirs if not d.startswith(".") and d not in ("build", "CMakeFiles")]
            if depth >= 5:
                dirs[:] = []
            for filename in files:
                if Path(filename).suffix.lower() in (".h", ".hh", ".hpp", ".hxx"):
                    headers.add((Path(root) / filename).resolve())
                    if len(headers) >= 256:
                        return sorted(headers), sorted({p for p in include_dirs if p.is_dir()})
    return sorted(p for p in headers if p.is_file()), sorted({p for p in include_dirs if p.is_dir()})


def ffi_type(ctype, desugared=""):
    t = re.sub(r"\b(const|volatile|restrict|_Atomic)\b", "", desugared or ctype).strip()
    if "(*" in t or "*" in t or "[" in t:
        if "char" in t and "*" in t:
            return "str"
        return "ptr"
    if re.search(r"\b(struct|union)\b", t):
        return "ptr"
    if re.search(r"\benum\b", t):
        return "i32"
    if re.search(r"\b(_Bool|bool)\b", t):
        return "bool"
    if "long double" in t:
        return "f64"
    if "double" in t:
        return "f64"
    if "float" in t:
        return "f32"
    if re.search(r"\b(unsigned|uint|size_t|uintptr_t)\b", t):
        if "char" in t or "8_t" in t: return "u8"
        if "short" in t or "16_t" in t: return "u16"
        if "int" in t or "32_t" in t: return "u32"
        return "u64"
    if re.search(r"\b(char|int8_t)\b", t): return "i8"
    if re.search(r"\b(short|int16_t)\b", t): return "i16"
    if re.search(r"\b(long long|int64_t|ssize_t|intptr_t)\b", t): return "i64"
    if re.search(r"\b(void)\b", t): return "void"
    return "i32"


def ffi_c_type(kind):
    return {
        "i8": "int8_t", "u8": "uint8_t",
        "i16": "int16_t", "u16": "uint16_t",
        "i32": "int32_t", "u32": "uint32_t",
        "i64": "int64_t", "u64": "uint64_t",
        "f32": "float", "f64": "double", "bool": "uint8_t",
        "str": "const char *", "ptr": "void *",
    }.get(kind, "void")


def parse_header(header, include_dirs, definitions, clang):
    command = [clang, "-x", "c", "-fsyntax-only", "-Wno-everything", "-Xclang", "-ast-dump=json"]
    command.extend(f"-I{d}" for d in include_dirs if Path(d).is_dir())
    command.extend(f"-D{d}" for d in definitions if d and not d.startswith("$<"))
    command.append(str(header))
    proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if proc.returncode:
        raise RuntimeError(f"cannot parse {header}:\n{proc.stderr.strip()}")
    root = json.loads(proc.stdout)
    main = str(header.resolve())
    functions = []
    def visit(node, current_file=None):
        loc = node.get("loc", {})
        file_name = loc.get("file") or node.get("range", {}).get("begin", {}).get("file") or current_file
        if file_name:
            try:
                current_file = str(Path(file_name).resolve())
            except OSError:
                pass
        if node.get("kind") == "FunctionDecl" and current_file == main:
            ftype = node.get("type", {}).get("qualType", "")
            if "..." not in ftype:
                params = [child for child in node.get("inner", []) if child.get("kind") == "ParmVarDecl"]
                functions.append((node.get("name", ""), ftype, node.get("type", {}).get("desugaredQualType", ""),
                                 params, node))
        for child in node.get("inner", []):
            visit(child, current_file)
    visit(root)
    return functions


def function_wrapper(function, header):
    name, full_type, _, params, node = function
    if not name or not re.fullmatch(r"[A-Za-z_]\w*", name):
        return None
    if node.get("variadic"):
        return None
    ret_type = full_type.split(" (", 1)[0].strip()
    ret_desugared = node.get("type", {}).get("desugaredQualType", "")
    ret_kind = ffi_type(ret_type, ret_desugared)
    arg_types = []
    arg_info = []
    for index, param in enumerate(params):
        ptype = param.get("type", {}).get("qualType", "int")
        pdesugared = param.get("type", {}).get("desugaredQualType", ptype)
        kind = ffi_type(ptype, pdesugared)
        by_value = bool(re.search(r"\b(struct|union)\b", pdesugared) and "*" not in pdesugared)
        cname = param.get("name") or f"arg{index}"
        arg_types.append(kind)
        arg_info.append((ptype, kind, by_value, cname))

    wrapper_name = "jbo_wrap_" + name
    result_is_record = bool(re.search(r"\b(struct|union)\b", ret_desugared or ret_type) and "*" not in (ret_desugared or ret_type))
    if ret_kind == "void" or result_is_record:
        c_ret = "void"
        if result_is_record:
            arg_types.insert(0, "ptr")
    else:
        c_ret = ffi_c_type(ret_kind)

    c_params = []
    call_args = []
    if result_is_record:
        c_params.append("void *jbo_out")
    for index, (ptype, kind, by_value, cname) in enumerate(arg_info):
        arg_name = f"jbo_arg{index}"
        c_params.append(f"{ffi_c_type(kind)} {arg_name}")
        if by_value:
            call_args.append(f"*(({ptype} *){arg_name})")
        else:
            call_args.append(f"({ptype}){arg_name}")
    if not c_params:
        c_params.append("void")
    call = f"{name}({', '.join(call_args)})"
    if result_is_record:
        body = f"  *( {ret_type} *)jbo_out = {call};\n"
    elif ret_kind == "void":
        body = f"  {call};\n"
    else:
        body = f"  return ({c_ret}){call};\n"
    c_text = f"{c_ret} {wrapper_name}({', '.join(c_params)}) {{\n{body}}}\n"
    signature = f"extern-fn @ALIAS@ {wrapper_name}"
    signature += (" " + " ".join(arg_types)) if arg_types else ""
    signature += " -> " + ("void" if result_is_record else ret_kind) + ".\n"
    return c_text, signature, name


def target_alias(target):
    stem = re.sub(r"[^a-z0-9]+", "-", target.lower()).strip("-")[:48] or "library"
    digest = hashlib.sha1(target.encode()).hexdigest()[:8]
    return f"{stem}-{digest}"


def generate_target(out, target, bridge, alias, info, jbo_exe):
    sources, include_dirs = target_headers(info, target, Path("."))
    linked = {target}
    changed = True
    targets = {record[1] for record in info if record[0] == "TARGET"}
    while changed:
        changed = False
        for record in info:
            if (record[0] == "LINK" and record[1] in linked and
                    record[2] in targets and record[2] not in linked):
                linked.add(record[2])
                changed = True
    definitions = [record[2] for record in info
                   if record[0] == "DEFINE" and record[1] in linked]
    jbo_bindings = []
    seen = set()
    skipped = []
    c_functions = []
    includes = []
    for index, header in enumerate(sources):
        temp_c = out / "src" / f".{bridge}-{index}.c"
        temp_jbo = out / "src" / f".{bridge}-{index}.jbo"
        command = [jbo_exe, "_wrap-header", alias, str(header), str(temp_c), str(temp_jbo)]
        for directory in include_dirs:
            command.extend(("-I", str(directory)))
        for definition in definitions:
            command.append("-D" + definition)
        proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if proc.returncode:
            print(f"Warning: {proc.stderr.strip() or f'cannot parse {header}'}", file=sys.stderr)
            continue
        c_text = temp_c.read_text(encoding="utf-8")
        jbo_text = temp_jbo.read_text(encoding="utf-8")
        for line in jbo_text.splitlines():
            if line.startswith("# skipped"):
                skipped.append(line.removeprefix("# skipped ").strip())
                continue
            match = re.match(r"extern-fn \S+ (\S+)", line)
            if not match:
                continue
            symbol = match.group(1)
            if symbol in seen:
                continue
            seen.add(symbol)
            jbo_bindings.append(line + "\n")
            function_pattern = re.compile(
                rf"(?ms)^(?:void|int\d+_t|uint\d+_t|float|double|const char \*|void \*) "
                rf"{re.escape(symbol)}\([^\n]*\) \{{\n.*?^\}}\n"
            )
            function_match = function_pattern.search(c_text)
            if function_match:
                c_functions.append(function_match.group(0))
        for line in c_text.splitlines():
            if line.startswith('#include "') and line not in includes:
                includes.append(line)
        temp_c.unlink(missing_ok=True)
        temp_jbo.unlink(missing_ok=True)
    if not c_functions:
        return None
    c_path = out / "src" / f"{bridge}.c"
    jbo_path = out / "src" / f"{bridge}.jbo"
    c_path.write_text("#include <stdint.h>\n#include <stdbool.h>\n" +
                      "\n".join(includes) + "\n" + "".join(c_functions), encoding="utf-8")
    return {
        "bridge": bridge,
        "alias": alias,
        "source": f"src/{bridge}.jbo",
        "bindings": jbo_bindings,
        "skipped": sorted(set(skipped)),
    }


def read_info(path):
    records = []
    for line in path.read_text(encoding="utf-8").splitlines():
        records.append(tuple(line.split("|")))
    targets = {}
    for record in records:
        if record[0] == "TARGET":
            targets[record[1]] = record[2:]
    return records, targets


def write_manifest(out, name, outputs):
    manifest = {
        "name": name,
        "author": "generated@jbo.org",
        "version": "0.1.0",
        "description": "Generated JBO FFI wrappers for a CMake project",
        "outputs": outputs,
    }
    (out / "jbo.package.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description="Generate JBO FFI wrappers from a CMake project")
    parser.add_argument("project", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--jbo-exe", required=True, type=Path)
    args = parser.parse_args()
    project = args.project.resolve()
    if not (project / "CMakeLists.txt").is_file():
        parser.error(f"{project} does not contain CMakeLists.txt")
    out = (args.output or project / "jbo-wrap").resolve()
    if out == project or project in out.parents:
        if out != project / "jbo-wrap":
            parser.error("output must not overwrite the source project")
    if out.exists() and any(out.iterdir()):
        parser.error(f"output directory is not empty: {out}")
    out.mkdir(parents=True, exist_ok=True)
    (out / "src").mkdir(exist_ok=True)
    build = out / "build"
    info_path = out / "cmake-targets.txt"
    hook = out / "jbo-wrap.cmake"
    write_hook(hook)

    jbo_exe = str(args.jbo_exe.resolve())

    def configure(build_bridges):
        run([
            "cmake", "-S", str(project), "-B", str(build),
            f"-DCMAKE_PROJECT_INCLUDE={hook}",
            f"-DJBO_WRAP_OUT={out}",
            f"-DJBO_WRAP_INFO={info_path}",
            f"-DJBO_WRAP_BUILD_BRIDGES={'ON' if build_bridges else 'OFF'}",
            "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
            "-DBUILD_SHARED_LIBS=ON",
        ])

    configure(False)
    info, targets = read_info(info_path)
    if not targets:
        parser.error("no STATIC, SHARED, or MODULE library targets were found")
    generated = []
    for name, properties in targets.items():
        target_type, source_dir, bridge = properties[:3]
        alias = target_alias(name)
        wrapper = generate_target(out, name, bridge, alias, info, jbo_exe)
        if wrapper:
            wrapper["target"] = name
            wrapper["target_type"] = target_type
            wrapper["source_dir"] = source_dir
            generated.append(wrapper)
        else:
            print(f"Warning: no callable functions found for CMake target {name}", file=sys.stderr)
    if not generated:
        parser.error("no callable C functions were found in the library headers")

    configure(True)
    outputs = []
    for wrapper in generated:
        target = wrapper["bridge"]
        run(["cmake", "--build", str(build), "--target", target, "--config", "Release"])
        candidates = [out / f"lib-{target}-Release.path", out / f"lib-{target}-.path"]
        path_file = next((p for p in candidates if p.is_file()), None)
        if path_file is None:
            parser.error(f"CMake did not report a built library for {target}")
        lib_path = path_file.read_text(encoding="utf-8").strip()
        source = out / wrapper["source"]
        text = f'load-lib {wrapper["alias"]} "{lib_path}".\n'
        text += "".join(wrapper["bindings"])
        source.write_text(text, encoding="utf-8")
        outputs.append({
            "name": wrapper["alias"],
            "type": "library",
            "sources": [wrapper["source"]],
        })
        if wrapper["skipped"]:
            print(f"Warning: skipped unsupported or variadic declarations in {wrapper['target']}: "
                  + ", ".join(wrapper["skipped"]), file=sys.stderr)
    package_name = re.sub(r"[^a-z0-9]+", "-", out.name.lower()).strip("-") or "cmake-wrap"
    write_manifest(out, package_name, outputs)
    try:
        info_path.unlink()
    except OSError:
        pass
    print(f"Wrapped {len(outputs)} CMake library target(s) into {out}")
    print(f"Add {out.parent} to JBO_PACKAGE_PATH to import these generated library wrappers.")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as exc:
        print(f"Error: command failed with exit status {exc.returncode}: {exc.cmd}", file=sys.stderr)
        sys.exit(exc.returncode or 1)
    except (OSError, json.JSONDecodeError, RuntimeError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        sys.exit(1)
