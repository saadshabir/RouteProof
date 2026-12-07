"""Identify a RouteProof build and the sources covered by its Git checkout."""
from pathlib import Path


def build_cache(binary):
    if binary.name != 'routeproof':
        return {}
    cache = binary.parent / 'CMakeCache.txt'
    in_config_dir = not cache.is_file()
    if in_config_dir:
        cache = binary.parent.parent / 'CMakeCache.txt'
        if not cache.is_file():
            return {}
    entries = {}
    for line in cache.read_text().splitlines():
        key, separator, value = line.partition('=')
        if separator and ':' in key and not key.startswith(('#', '//')):
            entries[key.split(':', 1)[0]] = value
    if entries.get('CMAKE_PROJECT_NAME') != 'RouteProof':
        return {}
    if in_config_dir and binary.parent.name not in entries.get('CMAKE_CONFIGURATION_TYPES', '').split(';'):
        return {}
    return entries


def source_checkout(entries):
    source = entries.get('CMAKE_HOME_DIRECTORY')
    if source:
        root = Path(source)
        if root.is_absolute() and all((root / name).is_file() for name in ('CMakeLists.txt', 'CMakePresets.json')):
            return root.resolve()
    return None


def git_tracks_sources(root, paths, run):
    git = ['git', '-C', str(root), 'ls-files', '-z']
    tracked = set(run([*git, '--cached', '--', '.']).split('\0'))
    if 'CMakeLists.txt' not in tracked:
        return False
    # New source files can belong to a dirty checkout. Ignored inputs are
    # absent from its status and cannot be attributed to a clean revision.
    untracked = set(paths) - tracked
    return not untracked or untracked.issubset(
        run([*git, '--others', '--exclude-standard', '--', '.']).split('\0'))
