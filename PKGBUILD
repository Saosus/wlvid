pkgname=wlvid
pkgver=1.0.0
pkgrel=1
pkgdesc="Lightweight live wallpaper daemon for wlroots-style Wayland compositors (Hyprland auto-pause)"
arch=(x86_64 aarch64)
license=(MIT)
depends=(ffmpeg wayland libglvnd json-c libva)
makedepends=(wayland-protocols)
build()   { cd "$startdir"; make; }
package() { cd "$startdir"; make DESTDIR="$pkgdir" PREFIX=/usr install; }
