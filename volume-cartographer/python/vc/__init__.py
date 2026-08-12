"""Python bindings for Volume Cartographer.

Keep the comparatively heavy Volume extension lazy.  Spiral imports the
independent native sampling and track modules after PyTorch, and eagerly
loading Volume here can initialize a second OpenMP-linked dependency stack
before the requested submodule is imported.
"""

__all__ = ["Volume"]


def __getattr__(name):
    if name == "Volume":
        from .volume import Volume
        return Volume
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
