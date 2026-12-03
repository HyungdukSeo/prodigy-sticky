import os
import subprocess

Import("env")

# Clean macOS AppleDouble (._*) files on exFAT volumes before compilation
project_dir = env.subst("$PROJECT_DIR")
for root, dirs, files in os.walk(project_dir):
    # Skip .git and .pio build caches for speed
    dirs[:] = [d for d in dirs if d not in (".git", ".pio")]
    for fname in files:
        if fname.startswith("._"):
            try:
                os.remove(os.path.join(root, fname))
            except OSError:
                pass

# Re-assert -Wno-error after ESP-IDF flags
for key in ("CCFLAGS", "CXXFLAGS", "CFLAGS"):
    env.Append(**{key: ["-Wno-error", "-Wno-format-truncation", "-Wno-error=format-truncation"]})
