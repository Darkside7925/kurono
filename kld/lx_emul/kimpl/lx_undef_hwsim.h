// lx_undef_hwsim: the container-only view of drivers/net/wireless/virtual/mac80211_hwsim.c,
// force-included for that one translation unit (and nothing else). hwsim has an optional virtio
// transport: if CONFIG_VIRTIO is reachable it registers a virtio driver and can carry its frames over
// a virtqueue to a host wmediumd.

#undef CONFIG_VIRTIO

// end of file.
