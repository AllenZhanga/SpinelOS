FROM archlinux:latest

# Configure domestic China mirrors, disable seccomp sandbox (for BuildKit/Rosetta containers) & enable multilib
RUN printf 'Server = https://mirrors.aliyun.com/archlinux/$repo/os/$arch\nServer = https://mirrors.tuna.tsinghua.edu.cn/archlinux/$repo/os/$arch\nServer = https://mirrors.ustc.edu.cn/archlinux/$repo/os/$arch\n' > /etc/pacman.d/mirrorlist \
    && sed -i '/^\[options\]/a DisableSandboxSyscalls' /etc/pacman.conf \
    && printf '\n[multilib]\nInclude = /etc/pacman.d/mirrorlist\n' >> /etc/pacman.conf \
    && pacman -Sy --noconfirm archlinux-keyring \
    && pacman -Syu --noconfirm \
    && pacman -S --noconfirm --needed \
        archiso \
        base-devel \
        cmake \
        pkgconf \
        gtk4 \
        webkitgtk-6.0 \
        gtk4-layer-shell \
        vte4 \
        wayland-protocols \
        wlr-protocols \
        labwc \
        xorg-server-xvfb \
        python \
        dbus \
        grim \
        noto-fonts-cjk \
        git \
    && pacman -Scc --noconfirm

WORKDIR /workspace

# Exercise the real PAM/Secret Service login path and optional Electron probes.
# These are build/test dependencies; ISO packages are selected independently.
RUN pacman -Syu --noconfirm \
    && pacman -S --noconfirm --needed gnome-keyring libsecret nss alsa-lib xorg-xwayland \
    && pacman -Scc --noconfirm

# Headless compositor tests need no host scheduling capabilities. A file cap
# outside Docker's bounding set prevents exec entirely; the ISO installs its
# own unmodified labwc package, independently of this test-tool copy.
RUN if [ -n "$(getcap /usr/bin/labwc)" ]; then setcap -r /usr/bin/labwc; fi

# Independent Wayland clipboard clients for cross-application file regressions.
RUN pacman -S --noconfirm --needed wl-clipboard && pacman -Scc --noconfirm
