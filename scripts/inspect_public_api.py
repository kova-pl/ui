#!/usr/bin/env python3
"""Require public SDK declarations and imports for Kova's Apple hosts."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
HOSTS = {
    "macosx": ("macos", "macos", "1", ("AppKit", "IOSurface")),
    "iphoneos": ("ios", "ios", "2", ("UIKit", "IOSurface")),
    "iphonesimulator": ("ios", "ios", "7", ("UIKit", "IOSurface")),
}
FRAMEWORKS = ("Foundation", "CoreFoundation", "CoreGraphics", "CoreText", "ImageIO", "QuartzCore")
SOURCE_SUFFIXES = {".h", ".hpp", ".m", ".mm", ".c", ".cc", ".cpp"}
IDENTIFIER = re.compile(r"[A-Za-z_]\w*", re.ASCII)
PRIVATE_NAME = re.compile(
    r"(?<![\w])(?:_+(?:UI|NS|CA|CG|CT|CF|AX|IOSurface)[A-Z]\w*"
    r"|(?:UI|NS|CA|CG|CT|CF|AX)Private\w*)"
)
PRIVATE_SELECTOR = re.compile(r"@selector\s*\(\s*_\w+")
PRIVATE_HEADER = re.compile(r"^\s*#\s*(?:include|import).*Private", re.MULTILINE)
DYNAMIC_LOOKUP = re.compile(
    r"\b(?:NSClassFromString|NSProtocolFromString|NSSelectorFromString|NSInvocation"
    r"|sel_(?:registerName|getUid)|dl(?:open|sym)|NS(?:LookupSymbolInImage|AddressOfSymbol)"
    r"|objc_(?:\w*(?:Class|Protocol|Ivar|Method|Property)\w*|msgSend\w*)"
    r"|(?:class|object|method|ivar|protocol)_(?:get|set|copy|add|replace|responds|conforms|isClass|exchange)\w*"
    r"|performSelector|methodForSelector|instanceMethodForSelector|forwardInvocation"
    r"|valueFor(?:Key(?:Path)?|UndefinedKey)|mutable(?:Array|Set|OrderedSet)ValueForKey(?:Path)?"
    r"|setValue\s*:[^;]*?\bfor(?:Key(?:Path)?|UndefinedKey)\s*:"
    r"|(?:setValuesForKeys|dictionaryWithValuesForKeys))(?=\W|$)"
)
OBJC_DECLARATION = re.compile(r"@(?:interface|implementation)\s+(\w+)")
OBJC_IMPORT = re.compile(r"_OBJC_(?:CLASS|METACLASS|PROTOCOL|EHTYPE)_\$_(\w+)$")
SELECTOR_STUB = re.compile(r"_objc_msgSend(?:Super2)?\$(.+)$")
SELECTOR = re.compile(r"[A-Za-z_]\w*(?::[A-Za-z_0-9]*)*:?$")
BUILD_VERSION = re.compile(r"\bcmd LC_BUILD_VERSION\s+cmdsize \d+\s+platform (\d+)\s+minos ([\d.]+)")
# Clang emits these linker references for language features even when their
# names do not have callable declarations in the SDK headers.
COMPILER_ABI = re.compile(
    r"(?:___cxa_[a-z_]+|___dynamic_cast|___(?:gxx|objc)_personality_v0|__Unwind_Resume"
    r"|___CFConstantStringClassReference|__NSConcrete(?:Global|Stack)Block"
    r"|___(?:bzero|chkstk_darwin|mem(?:cpy|move|set)_chk|stack_chk_fail|stack_chk_guard|kCFBoolean(?:True|False))"
    r"|__Block_(?:object_assign|object_dispose)"
    r"|__objc_empty_cache"
    r"|_objc_(?:alloc(?:WithZone|_init)?|autorelease(?:PoolPop|PoolPush|ReturnValue)?"
    r"|copyWeak|destroyWeak|enumerationMutation|initWeak|loadWeak(?:Retained)?|moveWeak"
    r"|msgSend(?:Super2|_stret|_fpret)?|opt_(?:new|class|isKindOfClass|respondsToSelector|self)"
    r"|release|retain(?:Autorelease(?:ReturnValue)?|AutoreleasedReturnValue|Block)?"
    r"|(?:release|retain)_x[0-9]+"
    r"|setProperty_(?:atomic|nonatomic)(?:_copy)?|storeStrong|storeWeak|unsafeClaimAutoreleasedReturnValue))$"
)


def run(*command):
    result = subprocess.run([str(arg) for arg in command], text=True, errors="replace", capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or result.stdout.strip() or " ".join(map(str, command)))
    return result.stdout


def host_sources(root):
    include = root / "include/kova/ui_host"
    for name in ("apple_common", "macos", "ios"):
        header = include / f"{'apple_common' if name == 'apple_common' else name + '_host'}.hpp"
        yield header
        folder = root / "src/ui_host" / name
        yield from sorted(p for p in folder.rglob("*") if p.suffix in SOURCE_SUFFIXES and p.is_file())


def inspect_source(path, source):
    for rule in (PRIVATE_NAME, PRIVATE_SELECTOR, PRIVATE_HEADER, DYNAMIC_LOOKUP):
        for match in rule.finditer(source):
            line = source.count("\n", 0, match.start()) + 1
            yield f"{path}:{line}: forbidden Apple API reference {match.group(0)!r}"
    # SDK classes may only acquire declarations from public SDK headers. A
    # local category on an SDK class could otherwise hide an undeclared method.
    for match in OBJC_DECLARATION.finditer(source):
        if not match[1].startswith("Kova"):
            line = source.count("\n", 0, match.start()) + 1
            yield f"{path}:{line}: host declarations must name a Kova Objective-C class"


def sdk_tokens(sysroot, frameworks, wanted):
    paths = [sysroot / "usr/include"]
    public = sysroot / "System/Library/Frameworks"
    paths.extend(public / f"{name}.framework" / "Headers" for name in frameworks)
    found = set()
    for directory in paths:
        if not directory.is_dir():
            raise RuntimeError(f"missing SDK include directory: {directory}")
        for header in directory.rglob("*.h"):
            if any("private" in part.lower() for part in header.relative_to(directory).parts):
                continue
            found.update(wanted.intersection(IDENTIFIER.findall(header.read_text(errors="replace"))))
            if found == wanted:
                return found
    return found


def nm_symbols(sdk, arch, file, *flags):
    output = run("xcrun", "--sdk", sdk, "nm", "-arch", arch, "-P", *flags, file)
    return {line.split()[0] for line in output.splitlines() if len(line.split()) == 4}


def implemented_selectors(metadata, classes):
    # The compiler emits synthesized accessors, block properties and inline
    # method definitions here regardless of how a source line was wrapped.
    for match in re.finditer(r"(?m)^\s*imp\s+0x[0-9a-fA-F]+\s+[+-]\[(\w+) (\S+)\]\s*$", metadata):
        if match[1] in classes and SELECTOR.fullmatch(match[2]):
            yield match[2]


def referenced_selectors(metadata):
    in_section = False
    for line in metadata.splitlines():
        if line.startswith("Contents of "):
            in_section = ",__objc_selrefs)" in line
        elif in_section and line.lstrip().startswith("0x"):
            tail = line.split()[-1]
            if SELECTOR.fullmatch(tail):
                yield tail


def selector_token(selector):
    head = selector.split(":", 1)[0]
    if head.startswith("set") and len(head) > 3 and head[3].isupper():
        return {head, head[3].lower() + head[4:]}
    return {head}


def declared_engine_symbols(ast, exported):
    # Clang reports SDK and transitive includes in this translation unit too.
    # The public engine ABI consists only of direct, external declarations.
    return {
        node["mangledName"] for node in ast["inner"]
        if node["kind"] == "FunctionDecl"
        and "includedFrom" not in node["loc"]
        and node.get("storageClass") != "static"
        and node.get("mangledName") == "_" + node["name"]
        and node["mangledName"] in exported
    }


def engine_symbols(root, clang, sdk, arch, engine_archive):
    headers = [root / "include/kova/pal/kova_scene_pal.h"]
    if engine_archive:
        exported = nm_symbols(sdk, arch, engine_archive, "-gU")
        if sdk == "macosx":
            headers.extend((root / "include/kova/pal/kova_sys_pal.h",
                            root / "include/kova/ffi/kova_ui_os_caps.h",
                            root / "src/ui_host/os_caps_platform.h"))
    else:
        # Standalone XCFrameworks ship without the application engine. Require
        # a matching public Kova export, never a prefix or header token alone.
        exported = {
            "_" + name for path in (root / "x").rglob("*.kova")
            for name in re.findall(r"(?m)^@export\s+pub fn (\w+)\s*\(", path.read_text())
        }
    symbols = set()
    for header in headers:
        ast = json.loads(run(*clang, "-x", "c", "-std=c11", "-fsyntax-only",
                             "-I", root / "include", "-Xclang", "-ast-dump=json", header))
        symbols.update(declared_engine_symbols(ast, exported))
    return symbols


def inspect_slice(root, sdk, sysroot, arch, archives, sources, frameworks, platform, os_name,
                  engine_archive):
    sdk_command = ("xcrun", "--sdk", sdk)
    imports, exports, selectors = set(), set(), set()
    classes = {
        match[1] for source in sources.values()
        for match in re.finditer(r"@implementation\s+(Kova\w+)\b", source)
    }
    local_methods = set()
    minimum = set()
    for path in archives:
        details = run(*sdk_command, "otool", "-arch", arch, "-l", path)
        versions = BUILD_VERSION.findall(details)
        if not versions or any(plat != platform for plat, _ in versions):
            raise RuntimeError(f"{path}: expected {sdk} Mach-O objects for {arch}")
        minimum.update(version for _, version in versions)
        imports.update(nm_symbols(sdk, arch, path, "-u"))
        exports.update(nm_symbols(sdk, arch, path, "-gU"))
        metadata = run(*sdk_command, "otool", "-arch", arch, "-ov", path)
        selectors.update(referenced_selectors(metadata))
        local_methods.update(implemented_selectors(metadata, classes))
        for section in ("__cstring", "__objc_methname", "__objc_classname"):
            output = run(*sdk_command, "otool", "-arch", arch, "-v", "-s", "__TEXT", section, path)
            for line in output.splitlines():
                if re.match(r"^\s*[0-9a-fA-F]{8,}\s+", line) and PRIVATE_NAME.search(line):
                    raise RuntimeError(f"{path}: forbidden Apple API name in {section}: {line.strip()}")

    if len(minimum) != 1:
        raise RuntimeError(f"{sdk}/{arch}: expected one deployment target, got {sorted(minimum)}")
    variant = "-simulator" if sdk == "iphonesimulator" else ""
    target = f"{arch}-apple-{os_name}{next(iter(minimum))}{variant}"
    clang = (*sdk_command, "clang++", "-isysroot", sysroot, "-target", target)

    names = {}
    external_symbols = imports - exports
    engine = external_symbols & engine_symbols(root, clang, sdk, arch, engine_archive)
    for symbol in external_symbols:
        if match := SELECTOR_STUB.fullmatch(symbol):
            selectors.add(match[1])
            continue
        match = OBJC_IMPORT.fullmatch(symbol)
        name = match[1] if match else symbol.removeprefix("_")
        if COMPILER_ABI.fullmatch(symbol):
            continue
        if PRIVATE_NAME.search(name) or DYNAMIC_LOOKUP.search(name):
            raise RuntimeError(f"forbidden undefined symbol: {symbol}")
        if symbol not in engine and not name.startswith("_Z"):
            names[symbol] = {name}
    for selector in selectors:
        key = f"Objective-C selector {selector}"
        if selector.startswith("_") or PRIVATE_NAME.search(selector) or DYNAMIC_LOOKUP.search(selector):
            raise RuntimeError(f"forbidden {key}")
        if selector not in local_methods:
            names[key] = selector_token(selector)

    found = sdk_tokens(sysroot, frameworks, set().union(*names.values()))
    if unknown := sorted(name for name, candidates in names.items() if not candidates & found):
        raise RuntimeError(f"{sdk}/{arch}: missing public SDK declarations:\n  " + "\n  ".join(unknown))

    # Objective-C property access and messages must resolve in the actual SDK.
    for source in sources:
        if source.suffix not in {".h", ".hpp"}:
            run(*clang, "-std=c++20", "-fobjc-arc", "-fsyntax-only",
                "-Werror=objc-method-access", "-Werror=undeclared-selector",
                "-Werror=unguarded-availability", "-I", source.parents[3] / "include", source)

    # Resolve every import, including C++, with public framework link flags only.
    with tempfile.TemporaryDirectory(prefix="kova-apple-api-") as temp:
        link = [*clang, "-dynamiclib", "-Wl,-fatal_warnings"]
        for archive in archives:
            link.extend(("-Xlinker", "-force_load", "-Xlinker", archive))
        # The application supplies only verified engine imports. In particular
        # all C++ imports must still link against the public frameworks.
        for symbol in sorted(engine):
            link.append(f"-Wl,-U,{symbol}")
        for framework in frameworks:
            link.extend(("-framework", framework))
        probe = Path(temp) / "public-api-probe.dylib"
        run(*link, "-o", probe)
        if "PrivateFrameworks/" in run(*sdk_command, "otool", "-L", probe):
            raise RuntimeError(f"{sdk}/{arch}: link probe depends on a private framework")
    print(f"PASS {sdk}/{arch}: {len(external_symbols)} imports, {len(selectors)} selectors")


def inspect(root, sdk, archives, engine_archive=None):
    sources = {p: p.read_text() for p in host_sources(root)}
    violations = [item for path, src in sources.items() for item in inspect_source(path, src)]
    if violations:
        raise RuntimeError("\n".join(violations))

    sdk_command = ("xcrun", "--sdk", sdk)
    sysroot = Path(run(*sdk_command, "--show-sdk-path").strip())
    host, os_name, platform, extra_frameworks = HOSTS[sdk]
    active = {p: s for p, s in sources.items() if p.parent.name in (host, "apple_common")}
    arch_sets = [set(run(*sdk_command, "lipo", "-archs", archive).split()) for archive in archives]
    if not arch_sets[0] or any(archs != arch_sets[0] for archs in arch_sets):
        raise RuntimeError("Apple host archives must contain matching architecture slices")
    for arch in sorted(arch_sets[0]):
        inspect_slice(root, sdk, sysroot, arch, archives, active, FRAMEWORKS + extra_frameworks,
                      platform, os_name, engine_archive)
    print(f"inspect-public-api: PASS ({len(sources)} source and header files, {sysroot.name})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--sdk", choices=HOSTS, required=True)
    parser.add_argument("--engine-archive", type=Path, help="Verify engine definitions in this archive")
    parser.add_argument("archives", type=Path, nargs="+", help="Apple host and shared archives")
    args = parser.parse_args()
    try:
        inspect(args.root.resolve(), args.sdk, [archive.resolve() for archive in args.archives], args.engine_archive)
    except (OSError, RuntimeError) as error:
        print(f"inspect-public-api: FAIL\n{error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
