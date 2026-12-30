# debian gui apps open as kurono windows through kwl-proxy
export XDG_RUNTIME_DIR=/run/user/0
export WAYLAND_DISPLAY=wayland-0
export GDK_BACKEND=wayland
export QT_QPA_PLATFORM=wayland
export SDL_VIDEODRIVER=wayland
export MOZ_ENABLE_WAYLAND=1
export LIBGL_ALWAYS_SOFTWARE=1
export TERM=xterm-256color
export LANG=C.UTF-8
