"""Build the patched WireGuard platform source without editing its install."""

from library_patches import build_patched_source


def build_source(env, node):
    return build_patched_source(env, node, "wireguard-platform")


if "Import" in globals():
    Import("env")
    env.AddBuildMiddleware(build_source, "*/wireguard/src/wireguard-platform.c")
