For the compilation to succeed you might need to install some additional packages.

For Debian/Ubuntu based distributions:
```
sudo apt install make clang libvulkan-dev libssl-dev libxi-dev libxrandr-dev libxcursor-dev libasound2-dev
```

For Arch based distributions:
```
sudo pacman -S make clang vulkan-devel openssl libxi libxrandr libxcursor alsa-lib
```

For Fedora/DNF based distributions:
```
sudo dnf install make clang vulkan-loader-devel openssl libXi libXrandr libXcursor alsa-lib alsa-lib-devel
```
