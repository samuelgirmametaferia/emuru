"""Finds the fonts the build bakes but the repository does not carry."""
import os

# EMURU_FONT_DIR is searched first, so that nothing has to be installed
# system-wide. Subfolders count: one folder per font is fine.
ROOTS = [os.environ.get("EMURU_FONT_DIR"), "/usr/share/fonts"]


def find(*names):
    """The path of the first of `names` found, or None."""
    for root in filter(None, ROOTS):
        for name in names:
            for folder, _dirs, files in sorted(os.walk(root)):
                if name in files:
                    return os.path.join(folder, name)
    return None
