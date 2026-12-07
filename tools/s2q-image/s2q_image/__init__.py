"""s2q-image: turn a Steam Frame recovery image into a Steam2Quest runtime bundle.

The Steam Frame recovery image is a GPT disk image (usually bzip2- or
zip-compressed). Its ``rootfs-A`` partition holds the read-only btrfs root
filesystem of the Frame's SteamOS. This package finds that partition, unpacks
the filesystem without needing to boot or flash anything, checks that it is an
aarch64 SteamOS userland, and writes a tarball that the Steam2Quest Android app
can install on a Meta Quest.

Nothing from Valve is bundled with Steam2Quest: users download the image
themselves from Valve and run this tool on their own copy.
"""

__version__ = "0.1.0"
