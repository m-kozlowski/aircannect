Import("env")

from pathlib import Path

root = Path(env.subst("$PROJECT_DIR")) / ".pio" / "generated-libs" / "libnfs"
env.Append(CPPPATH=[str(root / name) for name in
                    ("lib", "include/nfsc", "mount", "portmap", "nfs", "nfs4")])
env.Append(CPPDEFINES=["HAVE_CONFIG_H"])
env.Append(CCFLAGS=["-include", str(root / "lib" / "config.h")])
# libnfs uses the C type char * for string literals throughout its RPC API.
env.Append(CCFLAGS=["-Wno-write-strings"])
