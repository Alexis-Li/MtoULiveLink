# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Register an extracted Maya component as the MtoULiveLink Maya module.

`install.mel` at the component root loads this file by path and calls
`install_from_maya()`. The file uses only the standard library and Maya, never
the rest of `mtou_livelink`, so it also runs when another MtoU version is
already imported in the session.

Maya 2024 ignores a `.mod` entry whose path contains non-ASCII characters, so
a component extracted under such a path is copied into the Maya `modules`
folder and registered there by a relative path.
"""

import ast
import hashlib
import importlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile

MODULE_NAME = "MtoULiveLink"
ENTRY_FILE = "MtoULiveLink.py"
PACKAGE_DIR = "mtou_livelink"
MOD_FILE = MODULE_NAME + ".mod"
COPY_MARKER = ".mtou_module_copy"
LEGAL_FILES = ("LICENSE", "NOTICE")
SHELF_COMMAND = "import MtoULiveLink\nMtoULiveLink.run()"
SHELF_LABEL = "MtoU"
TITLE = "MtoU_LiveLink"
SAMPLER_MODULE = PACKAGE_DIR + "._maya_pose"
SAMPLER_TARGET = "cp310-win_amd64"
SAMPLER_FILE = "_maya_pose." + SAMPLER_TARGET + ".pyd"
SAMPLER_BUILD_FILE = "_maya_pose.build.json"
SAMPLER_ABI = 1
MAYA_YEAR = 2024

_VERSION_RE = re.compile(r'^__version__\s*=\s*["\']([^"\']+)["\']', re.MULTILINE)
_OPENS_TOOL_RE = re.compile(r"MtoULiveLink\.(run|main)\s*\(")


class InstallError(Exception):
    """The component cannot be installed; nothing was written."""


class NativeInUseError(InstallError):
    def __init__(self, native_file):
        self.native_file = native_file
        super().__init__(
            "旧安装的采样组件正在使用。请关闭所有使用这份安装的 Maya，再启动一个 Maya，"
            "打开 MtoU 前拖入 install.mel 完成升级。\n"
            "The installed sampler is in use. Close all Maya sessions using this installation, "
            "then start Maya and drag in install.mel before opening MtoU.")


class InstallPlan(object):
    """What one installation writes, moves and removes."""

    def __init__(self, root, version, modules_dir, module_path, copy_dir, conflicts,
                 remove_copy):
        self.root = root
        self.version = version
        self.mod_path = os.path.join(modules_dir, MOD_FILE)
        self.mod_text = "+ {0} {1} {2}\n".format(MODULE_NAME, version, module_path)
        # Folder whose `scripts` Maya loads: the extracted component or its copy.
        self.module_dir = os.path.normpath(copy_dir or os.path.join(modules_dir, module_path))
        self.scripts_dir = os.path.join(self.module_dir, "scripts")
        self.copy_dir = copy_dir
        self.conflicts = conflicts
        self.remove_copy = remove_copy


def _norm(path):
    return os.path.normcase(os.path.normpath(os.path.abspath(path)))


def _inside(path, folder):
    path, folder = _norm(path), _norm(folder)
    return path == folder or path.startswith(folder.rstrip(os.sep) + os.sep)


def _unique(paths):
    seen = set()
    result = []
    for path in paths:
        if _norm(path) not in seen:
            seen.add(_norm(path))
            result.append(path)
    return result


def _is_ascii(text):
    try:
        text.encode("ascii")
    except UnicodeEncodeError:
        return False
    return True


def _module_file(scripts, dotted):
    base = os.path.join(scripts, *dotted.split("."))
    for candidate in (base + ".py", os.path.join(base, "__init__.py")):
        if os.path.isfile(candidate):
            return candidate
    return None


def _top_level_names(tree):
    names = set()
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.ClassDef)):
            names.add(node.name)
        elif isinstance(node, (ast.Import, ast.ImportFrom)):
            names.update((alias.asname or alias.name).split(".")[0] for alias in node.names)
        elif isinstance(node, ast.Assign):
            names.update(target.id for target in node.targets if isinstance(target, ast.Name))
    return names


def _parse(path):
    with open(path, "rb") as handle:
        return ast.parse(handle.read(), path)


def missing_runtime_files(scripts):
    """Files under `scripts` the entry imports, directly or not, that are missing or unparsable.

    The package imports its modules statically, so walking the import
    statements from the entry file finds every file a session needs.
    """
    missing = []
    parsed = {}
    queue = [(os.path.join(scripts, ENTRY_FILE), "")]
    seen = set()

    def tree_of(path):
        if path not in parsed:
            try:
                parsed[path] = _parse(path)
            except (OSError, SyntaxError, ValueError):
                parsed[path] = None
                missing.append(path)
        return parsed[path]

    def require(dotted):
        """Queue `dotted` and its parent packages; return its file or None."""
        found = None
        parts = dotted.split(".")
        for depth in range(1, len(parts) + 1):
            name = ".".join(parts[:depth])
            found = _module_file(scripts, name)
            if found is None:
                is_module = depth == len(parts) and name != PACKAGE_DIR
                path = os.path.join(scripts, *parts[:depth]) + (
                    ".py" if is_module else os.sep + "__init__.py")
                if path not in missing:
                    missing.append(path)
                return None
            package = name if found.endswith("__init__.py") else ".".join(parts[:depth - 1])
            queue.append((found, package))
        return found

    while queue:
        path, package = queue.pop()
        if path in seen:
            continue
        seen.add(path)
        tree = tree_of(path)
        if tree is None:
            continue
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                targets = [(alias.name, ()) for alias in node.names]
            elif isinstance(node, ast.ImportFrom):
                if node.level:
                    parts = package.split(".") if package else []
                    parts = parts[:len(parts) - (node.level - 1)]
                    base = ".".join(parts + ([node.module] if node.module else []))
                else:
                    base = node.module or ""
                targets = [(base, tuple(alias.name for alias in node.names))]
            else:
                continue
            for dotted, names in targets:
                if dotted != PACKAGE_DIR and not dotted.startswith(PACKAGE_DIR + "."):
                    continue
                found = require(dotted)
                if not found or not found.endswith("__init__.py"):
                    continue
                # A name a package does not define itself is one of its modules.
                tree = tree_of(found)
                defined = _top_level_names(tree) if tree is not None else set()
                for name in names:
                    if name != "*" and name not in defined:
                        require(dotted + "." + name)
    return missing


def content_digest(scripts):
    """SHA-256 of the entry, package sources and installed sampler."""
    digest = hashlib.sha256()
    files = [ENTRY_FILE]
    package = os.path.join(scripts, PACKAGE_DIR)
    for folder, dirs, names in os.walk(package):
        dirs[:] = sorted(name for name in dirs if name != "__pycache__")
        files.extend(os.path.relpath(os.path.join(folder, name), scripts)
                     for name in names
                     if name.endswith(".py") or name in (SAMPLER_FILE, SAMPLER_BUILD_FILE))
    for relative in sorted(path.replace(os.sep, "/") for path in files):
        path = os.path.join(scripts, relative)
        if not os.path.isfile(path):
            continue
        digest.update(relative.encode("utf-8") + b"\0")
        with open(path, "rb") as handle:
            digest.update(handle.read() + b"\0")
    return digest.hexdigest()


def _bad_sampler(file_name, reason):
    return InstallError(
        "Maya 采样组件缺失或损坏：{0}。请重新完整解压 Maya 组件。\n"
        "Missing or damaged Maya sampler: {0} ({1}). Extract the whole Maya component "
        "again.".format(file_name, reason))


def read_sampler_bundle(folder, version):
    """Read the metadata and image, returning the exact bytes verified."""
    try:
        with open(os.path.join(folder, SAMPLER_BUILD_FILE), "rb") as handle:
            receipt = handle.read()
        build = json.loads(receipt)
    except (OSError, ValueError) as error:
        raise _bad_sampler(SAMPLER_BUILD_FILE, "build record unreadable") from error

    def valid_hex(key, length):
        value = build.get(key)
        return isinstance(value, str) and re.fullmatch("[0-9a-f]{%d}" % length, value)

    if (not isinstance(build, dict) or build.get("component_version") != version
            or build.get("sampler_abi") != SAMPLER_ABI or build.get("target") != SAMPLER_TARGET
            or type(build.get("maya_api")) is not int or build["maya_api"] // 10000 != MAYA_YEAR
            or type(build.get("compiler")) is not int or build["compiler"] < 193000000
            or "source_revision" not in build
            or (build["source_revision"] is not None and not valid_hex("source_revision", 40))
            or not valid_hex("build_inputs_sha256", 64)
            or not valid_hex("binary_sha256", 64)):
        raise _bad_sampler(SAMPLER_BUILD_FILE, "Maya 2024 Win64 build record or version mismatch")
    try:
        with open(os.path.join(folder, SAMPLER_FILE), "rb") as handle:
            image = handle.read()
    except OSError as error:
        raise _bad_sampler(SAMPLER_FILE, "native file unreadable") from error
    if hashlib.sha256(image).hexdigest() != build["binary_sha256"]:
        raise _bad_sampler(SAMPLER_FILE, "SHA-256 mismatch")
    if not _is_maya_sampler_image(image):
        raise _bad_sampler(SAMPLER_FILE, "expected a Win64 Maya 2024 Python 3.10 sampler")
    return build, image, receipt


def _is_maya_sampler_image(image):
    if len(image) < 64 or image[:2] != b"MZ":
        return False
    offset, = struct.unpack_from("<I", image, 60)
    if offset < 64 or offset + 26 > len(image) or image[offset:offset + 4] != b"PE\0\0":
        return False
    machine, = struct.unpack_from("<H", image, offset + 4)
    flags, magic = struct.unpack_from("<HH", image, offset + 22)
    return (machine == 0x8664 and flags & 0x2000 and magic == 0x20b
            and b"python310.dll\0" in image and b"OpenMaya.dll\0" in image
            and b"PyInit__maya_pose\0" in image)


def read_component_version(scripts):
    """Read the version and verify the complete Python import tree."""
    missing = [os.path.join(scripts, ENTRY_FILE)]
    if os.path.isfile(missing[0]):
        missing = missing_runtime_files(scripts)
    config = os.path.join(scripts, PACKAGE_DIR, "config.py")
    if not missing and not os.path.isfile(config):
        missing = [config]
    if missing:
        raise InstallError(
            "安装包不完整或已损坏：{0}。请重新完整解压 Maya 组件后再拖入 install.mel。\n"
            "Incomplete or damaged package: {0}. Extract the whole Maya component "
            "again, then drag install.mel in.".format(
                os.path.relpath(missing[0], os.path.dirname(scripts)).replace(os.sep, "/")))
    with open(config, encoding="utf-8") as handle:
        match = _VERSION_RE.search(handle.read())
    if not match:
        raise InstallError("无法读取 MtoU_LiveLink 版本号。\n"
                           "The MtoU_LiveLink version cannot be read.")
    return match.group(1)


def component_version(root):
    """Return the version of a complete extracted component or raise InstallError."""
    scripts = os.path.join(root, "scripts")
    version = read_component_version(scripts)
    read_sampler_bundle(os.path.join(scripts, PACKAGE_DIR), version)
    return version


# Only retire files made entirely of recognized MtoU registrations. A Maya
# module file can also contain other modules or custom environment settings.
_REGISTRATION = re.compile(
    r"\+\s+(?:(?:MAYAVERSION|PLATFORM|LOCALE):\S+\s+)*"
    r"(?P<name>\S+)\s+\S+\s+.+"
)


def _registrations(mod_path, module_dirs):
    paths = []
    for folder in module_dirs:
        if os.path.isdir(folder):
            paths.extend(os.path.join(folder, name) for name in sorted(os.listdir(folder))
                         if name.lower().endswith(".mod"))
    owned = {}
    for path in _unique(paths):
        try:
            with open(path, "rb") as handle:
                data = handle.read()
        except OSError as error:
            raise InstallError(
                "无法检查模块配置 {0}。请确认文件可读后重新拖入 install.mel。\n"
                "Check read access to {0}, then retry install.mel.\n{1}".format(path, error))
        text = data.decode("utf-8-sig", errors="replace")
        lines = [line.strip() for line in text.splitlines()
                 if line.strip() and not line.lstrip().startswith("#")]
        matches = [_REGISTRATION.fullmatch(line) for line in lines]
        names = {match["name"] for match in matches if match}
        if _norm(path) != _norm(mod_path) and MODULE_NAME not in names:
            # An incomplete declaration cannot be safely removed either.
            if not any(not match and line.startswith(("+", "-")) and MODULE_NAME in line.split()
                       for line, match in zip(lines, matches)):
                continue
        if (names != {MODULE_NAME} or not all(matches) or "\ufffd" in text
                or "\x00" in text or os.path.islink(path)):
            others = ", ".join(sorted(names - {MODULE_NAME}))
            details = "\n其他工具 / Other tools: " + others if others else ""
            raise InstallError(
                "无法确认以下配置仅供 MtoULiveLink 使用，已停止安装。\n{0}{1}\n"
                "请保留其他工具的配置，只移出旧的 MtoULiveLink 注册，并为其他工具使用"
                "不同于 MtoULiveLink.mod 的文件名。确认后重新拖入 install.mel。\n"
                "Cannot verify exclusive MtoULiveLink ownership. Keep other tools in a "
                "separate .mod file, remove only the old MtoULiveLink registration, "
                "then retry install.mel.".format(path, details))
        owned[path] = data
    return owned


def _is_managed_copy(folder):
    return os.path.isfile(os.path.join(folder, COPY_MARKER))


def plan_install(root, modules_dir, script_dirs, module_dirs):
    """Decide the `.mod`, any copy and the conflicting earlier installs."""
    root = os.path.abspath(root)
    version = component_version(root)
    copy_target = os.path.join(modules_dir, MODULE_NAME)
    copy_dir = None
    if _is_ascii(root):
        module_path = root.replace(os.sep, "/")
    elif _norm(os.path.dirname(root)) == _norm(modules_dir) and _is_ascii(
            os.path.basename(root)):
        module_path = os.path.basename(root)
    else:
        if _inside(root, copy_target):
            raise InstallError(
                "请把 Maya 组件解压到 {0} 以外的文件夹后再拖入 install.mel。\n"
                "Extract the Maya component outside {0}, then drag install.mel in.".format(
                    copy_target))
        copy_dir = copy_target
        module_path = MODULE_NAME
    plan = InstallPlan(root, version, modules_dir, module_path, copy_dir, [], False)
    module_dir = plan.module_dir
    managed_copy = os.path.isdir(copy_target) and _is_managed_copy(copy_target)
    plan.remove_copy = (copy_dir is None and managed_copy
                        and not _inside(module_dir, copy_target))

    conflicts = []
    for folder in script_dirs:
        for name in (ENTRY_FILE, PACKAGE_DIR):
            path = os.path.join(folder, name)
            # The managed copy is replaced or removed with the install, not deleted as a conflict.
            if (os.path.exists(path) and not _inside(path, root) and not _inside(path, module_dir)
                    and not (managed_copy and _inside(path, copy_target))):
                conflicts.append(path)
    plan.module_dirs = _unique([modules_dir] + list(module_dirs))
    plan.registrations = _registrations(plan.mod_path, plan.module_dirs)
    conflicts.extend(path for path in plan.registrations if _norm(path) != _norm(plan.mod_path))
    if copy_dir and os.path.exists(copy_dir) and not _is_managed_copy(copy_dir):
        conflicts.append(copy_dir)
    plan.conflicts = _unique(conflicts)
    removed = plan.conflicts + ([copy_target] if plan.remove_copy else [])
    for path in removed:
        if _inside(root, path):
            raise InstallError(
                "安装源位于将被删除的旧版安装 {0} 中。请把 Maya 组件解压到其他文件夹后再拖入 "
                "install.mel。\nExtract the Maya component outside the earlier installation "
                "{0}, then drag install.mel in.".format(path))
    _preflight_native_removal(plan)
    return plan


def _native_is_loaded(path):
    if os.name != "nt":
        return False
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create_file = kernel.CreateFileW
    create_file.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                            wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create_file.restype = wintypes.HANDLE
    close_handle = kernel.CloseHandle
    close_handle.argtypes = (wintypes.HANDLE,)
    close_handle.restype = wintypes.BOOL
    # Windows denies write access to a loaded image, including in other processes.
    # GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING
    handle = create_file(os.path.realpath(path), 0x40000000, 7, None, 3, 0, None)
    if handle != ctypes.c_void_p(-1).value:
        close_handle(handle)
        return False
    error = ctypes.get_last_error()
    if error in (32, 33, 1224):  # Sharing violation, lock violation, mapped file.
        return True
    # A file can disappear if someone removes an installation concurrently.
    if error in (2, 3):
        return False
    raise ctypes.WinError(error)


def _locked_sampler(folder):
    for candidate in (os.path.join(folder, SAMPLER_FILE),
                      os.path.join(folder, "scripts", PACKAGE_DIR, SAMPLER_FILE)):
        if os.path.isfile(candidate) and _native_is_loaded(candidate):
            return candidate
    return None


def _preflight_native_removal(plan):
    copy_target = os.path.join(os.path.dirname(plan.mod_path), MODULE_NAME)
    loaded_module_file = getattr(sys.modules.get(SAMPLER_MODULE), "__file__", None)

    def loaded_in(folder):
        if loaded_module_file and _inside(loaded_module_file, folder):
            return loaded_module_file
        return _locked_sampler(folder)

    replace_copy = bool(plan.copy_dir)
    if plan.remove_copy or replace_copy:
        loaded_copy = loaded_in(copy_target)
        if loaded_copy:
            if (plan.remove_copy or not _is_managed_copy(copy_target)
                    or content_digest(plan.scripts_dir) !=
                    content_digest(os.path.join(plan.root, "scripts"))):
                raise NativeInUseError(loaded_copy)
            replace_copy = False

    for folder in plan.conflicts:
        loaded_file = loaded_in(folder)
        if loaded_file:
            raise NativeInUseError(loaded_file)
    return replace_copy


def apply_install(plan):
    """Check and stage the new install before removing old entries."""
    if component_version(plan.root) != plan.version:
        raise InstallError("安装包在安装期间发生变化。\nThe package changed during installation.")
    replace_copy = _preflight_native_removal(plan)
    modules_dir = os.path.dirname(plan.mod_path)
    os.makedirs(modules_dir, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".mtou-install-", dir=modules_dir) as temporary:
        staged_copy = os.path.join(temporary, MODULE_NAME)
        if replace_copy:
            staged_scripts = os.path.join(staged_copy, "scripts")
            shutil.copytree(os.path.join(plan.root, "scripts"), staged_scripts,
                            ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
            expected = content_digest(os.path.join(plan.root, "scripts"))
            if content_digest(staged_scripts) != expected:
                raise InstallError("安装副本校验失败。\n"
                                   "Installed sampler copy failed verification.")
            read_sampler_bundle(os.path.join(staged_scripts, PACKAGE_DIR), plan.version)
            for name in LEGAL_FILES:
                source = os.path.join(plan.root, name)
                if os.path.isfile(source):
                    shutil.copy2(source, os.path.join(staged_copy, name))
            with open(os.path.join(staged_copy, COPY_MARKER), "w", encoding="utf-8") as handle:
                handle.write(plan.root + "\n")

        staged_mod = os.path.join(temporary, MOD_FILE)
        with open(staged_mod, "w", encoding="ascii", newline="\n") as handle:
            handle.write(plan.mod_text)

        retired = list(plan.conflicts)
        if plan.remove_copy or replace_copy:
            retired.append(os.path.join(modules_dir, MODULE_NAME))
        # Confirmation and copying may take time. Recheck even the default
        # registration and newly created files before moving any old entries.
        current = _registrations(plan.mod_path, plan.module_dirs)
        for path in plan.registrations.keys() | current.keys():
            if plan.registrations.get(path) != current.get(path):
                raise InstallError(
                    "安装期间模块配置发生变化，请检查 {0} 后重新拖入 install.mel。\n"
                    "Module configuration changed. Check {0}, then retry install.mel.".format(path))
        _commit_install(plan, staged_copy if replace_copy else None, staged_mod, retired)
    return list(plan.conflicts)


def _commit_install(plan, staged_copy, staged_mod, retired):
    # Move whole entries before registering the new module. This preserves every
    # old file if Windows blocks a move or the final .mod replacement fails.
    moved = []
    new_copy = False
    try:
        for path in sorted(_unique(retired), key=lambda path: len(_norm(path))):
            if not os.path.lexists(path) or any(_inside(path, old) for old, _ in moved):
                continue
            backup_dir = tempfile.mkdtemp(prefix=".mtou-previous-", dir=os.path.dirname(path))
            backup = os.path.join(backup_dir, os.path.basename(path))
            try:
                os.replace(path, backup)
            except OSError:
                os.rmdir(backup_dir)
                raise
            moved.append((path, backup))
            # Catch a Maya process that loaded the image between the first check
            # and the move, while the original name is no longer openable.
            locked = _locked_sampler(backup)
            if locked:
                raise NativeInUseError(os.path.join(path, os.path.relpath(locked, backup)))
        if staged_copy:
            os.replace(staged_copy, plan.copy_dir)
            new_copy = True
        os.replace(staged_mod, plan.mod_path)
    except (InstallError, OSError):
        if new_copy:
            os.replace(plan.copy_dir, staged_copy)
        for path, backup in reversed(moved):
            os.replace(backup, path)
            os.rmdir(os.path.dirname(backup))
        raise
    for _, backup in moved:
        shutil.rmtree(os.path.dirname(backup), ignore_errors=True)


def opens_tool(command):
    """True when a shelf command opens MtoU_LiveLink."""
    return bool(command) and "MtoULiveLink" in command and bool(_OPENS_TOOL_RE.search(command))


def saved_shelf_has_button(shelf_dir):
    """True when a saved shelf file already holds an MtoU button."""
    if not shelf_dir or not os.path.isdir(shelf_dir):
        return False
    for name in os.listdir(shelf_dir):
        if not name.lower().endswith(".mel"):
            continue
        try:
            with open(os.path.join(shelf_dir, name), encoding="utf-8", errors="replace") as handle:
                if opens_tool(handle.read()):
                    return True
        except OSError:
            continue
    return False


def stale_loaded_file(scripts_dir, modules=None):
    """File of loaded MtoU code that differs from what `scripts_dir` now holds, if any.

    Loaded code matches only when it came from `scripts_dir` and the package
    recorded the same content digest when it was imported; a release without
    that record never matches.
    """
    modules = sys.modules if modules is None else modules
    loaded = [(name, getattr(modules.get(name), "__file__", None))
              for name in (MODULE_NAME, PACKAGE_DIR, SAMPLER_MODULE)]
    loaded = [(name, path) for name, path in loaded if path]
    if not loaded:
        return None
    for _name, path in loaded:
        if not _inside(path, scripts_dir):
            return path
    recorded = getattr(modules.get(PACKAGE_DIR), "LOADED_DIGEST", None)
    if recorded is None or recorded != content_digest(scripts_dir):
        return loaded[0][1]
    return None


def activate(plan, modules=None, path=None):
    """Make the module importable now; return the file that requires a restart, if any."""
    stale = stale_loaded_file(plan.scripts_dir, modules)
    if stale:
        return stale
    path = sys.path if path is None else path
    if _norm(plan.scripts_dir) not in [_norm(entry) for entry in path if entry]:
        path.insert(0, plan.scripts_dir)
    importlib.invalidate_caches()
    return None


# ---------------------------------------------------------------- Maya side
def _maya_locations(cmds):
    app_dir = os.path.normpath(cmds.internalVar(userAppDir=True))
    script_dirs = [os.path.join(app_dir, "scripts"),
                   os.path.normpath(cmds.internalVar(userScriptDir=True))]
    script_dirs += [entry for entry in sys.path if entry and _inside(entry, app_dir)]
    module_dirs = [os.path.join(app_dir, "modules")]
    module_dirs += [entry for entry in os.environ.get("MAYA_MODULE_PATH", "").split(os.pathsep)
                    if entry and _inside(entry, app_dir)]
    return app_dir, _unique(script_dirs), _unique(module_dirs)


def _ensure_shelf_button(cmds, mel):
    """Keep an existing MtoU button or add one to the current shelf; return its state."""
    top = mel.eval("$mtouShelfTop = $gShelfTopLevel")
    for shelf in cmds.tabLayout(top, query=True, childArray=True) or []:
        for button in cmds.shelfLayout(shelf, query=True, childArray=True) or []:
            if cmds.shelfButton(button, exists=True) and opens_tool(
                    cmds.shelfButton(button, query=True, command=True)):
                return "kept"
    if saved_shelf_has_button(cmds.internalVar(userShelfDir=True)):
        return "kept"
    shelf = cmds.tabLayout(top, query=True, selectTab=True)
    cmds.shelfButton(parent=shelf, label=SHELF_LABEL, imageOverlayLabel=SHELF_LABEL,
                     annotation=TITLE, image="pythonFamily.png", sourceType="python",
                     command=SHELF_COMMAND)
    mel.eval("saveAllShelves $gShelfTopLevel")
    return "added"


def _message(plan, restart_file, shelf, removed):
    lines = ["MtoU_LiveLink {0} 已安装。".format(plan.version)]
    if restart_file:
        lines.append("当前 Maya 运行的是另一份 MtoU 代码（{0}），请重启 Maya 后再打开。".format(
            restart_file))
    if shelf == "added":
        lines.append("已在当前工具架添加 MtoU 按钮。")
    elif shelf == "kept":
        lines.append("沿用工具架上已有的 MtoU 按钮。")
    if plan.copy_dir:
        lines.append("解压路径包含中文等非英文字符，Maya 无法从该路径加载，已将工具复制到 {0}；"
                     "解压目录可以删除。".format(plan.copy_dir))
    else:
        lines.append("请保留解压目录 {0}：移动或删除它会使工具无法加载。".format(plan.module_dir))
    if removed:
        lines.append("已删除 {0} 处旧版安装。".format(len(removed)))
    return "\n".join(lines)


def _supports_current_host(cmds):
    return (os.name == "nt" and struct.calcsize("P") == 8 and sys.version_info[:2] == (3, 10)
            and cmds.about(apiVersion=True) // 10000 == MAYA_YEAR)


def install_from_maya(root, delete_conflicts=False):
    """Install from a Maya session; called by install.mel. Returns the result.

    An interactive session asks before deleting earlier installs. A batch
    session cannot ask, so it deletes them only with `delete_conflicts=True`
    and otherwise refuses without changing anything.
    """
    import maya.cmds as cmds
    import maya.mel as mel

    interactive = not cmds.about(batch=True)

    def tell(message):
        if interactive:
            cmds.confirmDialog(title=TITLE, message=message, button=["OK"])
        else:
            print(message)

    def blocked(error):
        tell(str(error))
        return {"installed": False, "error": str(error),
                "restart_required": error.native_file}

    try:
        if not _supports_current_host(cmds):
            raise InstallError("需要 Windows 64 位版 Maya 2024。\n"
                               "Maya 2024 for Windows (64-bit) is required.")
        app_dir, script_dirs, module_dirs = _maya_locations(cmds)
        plan = plan_install(root, os.path.join(app_dir, "modules"), script_dirs, module_dirs)
    except NativeInUseError as error:
        return blocked(error)
    except (InstallError, OSError) as error:
        tell(str(error))
        return {"installed": False, "error": str(error)}

    listed = "\n".join("  " + path for path in plan.conflicts)
    if plan.conflicts and not interactive and not delete_conflicts:
        message = ("发现会与新版本冲突的旧版安装：\n{0}\n批处理模式无法确认删除，未做任何修改。\n"
                   "Earlier installations conflict; batch mode cannot confirm deleting them, "
                   "so nothing was changed.".format(listed))
        tell(message)
        return {"installed": False, "error": message, "conflicts": plan.conflicts}
    if plan.conflicts and interactive:
        answer = cmds.confirmDialog(
            title=TITLE, button=["删除并继续", "取消"], defaultButton="删除并继续",
            cancelButton="取消", dismissString="取消",
            message="发现会与新版本冲突的旧版安装：\n{0}\n\n继续将删除它们；"
                    "取消则不做任何修改。".format(listed))
        if answer != "删除并继续":
            return {"installed": False, "cancelled": True, "conflicts": plan.conflicts}

    try:
        removed = apply_install(plan)
    except NativeInUseError as error:
        return blocked(error)
    except (InstallError, OSError) as error:
        message = "安装失败 / Installation failed\n{0}".format(error)
        if isinstance(error, OSError):
            message += ("\n请检查目录写入权限和文件占用情况，再重新拖入 install.mel。"
                        "\nCheck write access and file locks, then retry install.mel.")
        tell(message)
        return {"installed": False, "error": message}
    restart_file = activate(plan)
    shelf = _ensure_shelf_button(cmds, mel) if interactive else None
    message = _message(plan, restart_file, shelf, removed)
    tell(message)
    return {"installed": True, "version": plan.version, "mod_path": plan.mod_path,
            "mod_text": plan.mod_text, "module_dir": plan.module_dir,
            "copied": bool(plan.copy_dir), "removed": removed,
            "restart_required": restart_file, "shelf": shelf, "message": message}
