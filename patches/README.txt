Aurora local patches (external/aurora is not tracked).
Base commit: f77492f74b0a81895511220bafa6bdc7e8bb9734
Apply: git -C external/aurora apply ../../patches/aurora-local.patch
Refresh: git -C external/aurora diff > patches/aurora-local.patch
