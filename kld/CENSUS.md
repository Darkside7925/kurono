# KLD census

How far the compatibility layer is from *almost any upstream Linux driver loads and works*.
The report is written from the tables that `kld/tools/census_all.sh` produces. Kernel `6.12.99`,
one row per driver. Machine-readable tables: `kld/build/census.tsv` (drivers) and
`kld/build/census_syms.tsv` (per symbol).

State of every external symbol a driver references from outside itself:

| state | meaning |
|---|---|
| **implemented** | provided for real: hand-written `lx_emul/kimpl` shim or an unmodified upstream core linked in |
| **core** | provided by an imported upstream `Linux` object (lib/, net/ethernet, ...) |
| **stubbed** | only an auto-generated aborting stub exists - the phase-2 work queue |
| **stubdata** | referenced from an executable section but never called: the code reads its value or computes its address. If it is data (the usual case), a function stub corrupts it and it must become a real data provider; if it is a function whose address is passed on, the stub only aborts when it is invoked |
| **missing** | nobody provides it; the container cannot link |

A symbol whose address is only *stored* in a data table (the common ops-table function pointer: `R_X86_64_64` in `.data.rel.ro`) and never called is plain **stubbed**, not **stubdata**: the stub aborts only if that pointer is invoked, which is the normal contract for a not-yet-implemented function. It is counted as work, not as corruption.

## Census results

| | drivers |
|---|---|
| listed | 416 |
| built (census ok) | 415 |
| built, but reads a data symbol behind a function stub | 0 |
| compiled, but nothing to measure: the pinned config makes every object empty | 0 |
| blocked: data symbols need real providers | 0 |
| FAIL(compile): the driver does not build against the shim yet | 0 |
| FAIL(source): the Kbuild lists a source this kernel tree lacks | 1 |
| enabled by the pinned config today | 88 (21%) |

Every row is a census result, not a script error. `notfound`: the list names a module this tree does not have. `FAIL(source)`: it is in the tree but its Kbuild lists a `.c` the tree lacks (usually a generated file the real build creates, sometimes a genuinely missing source - the row names it). `FAIL(compile)`: the source does not compile against the shim yet. `ok(empty)`: it compiled, but every object was empty, so the row measured no symbols and is not counted as built.

## Coverage per subsystem

Coverage is real symbols / needed symbols over the drivers that built, so a driver that fails to compile does not drag the subsystem's number.

| subsystem | drivers | built | needed | real | stubbed | missing | coverage |
|---|---|---|---|---|---|---|---|
| net/ethernet | 87 | 87 | 22178 | 20621 | 1557 | 0 | 92% |
| net/wireless | 81 | 81 | 23682 | 20411 | 3271 | 0 | 86% |
| gpu/drm | 56 | 55 | 15863 | 10932 | 4931 | 0 | 68% |
| drivers/hid | 21 | 21 | 5347 | 5267 | 80 | 0 | 98% |
| usb/serial | 18 | 18 | 3202 | 2901 | 301 | 0 | 90% |
| drivers/bluetooth | 16 | 16 | 3005 | 2712 | 293 | 0 | 90% |
| i2c/busses | 15 | 15 | 2574 | 2478 | 96 | 0 | 96% |
| usb/host | 8 | 8 | 1946 | 1775 | 171 | 0 | 91% |
| drivers/input | 8 | 8 | 1586 | 1576 | 10 | 0 | 99% |
| input/touchscreen | 8 | 8 | 1732 | 1668 | 64 | 0 | 96% |
| sound/soc/sof | 8 | 8 | 1762 | 1460 | 302 | 0 | 82% |
| input/mouse | 7 | 7 | 1474 | 1417 | 57 | 0 | 96% |
| drivers/virtio | 7 | 7 | 1343 | 1210 | 133 | 0 | 90% |
| drivers/i2c | 6 | 6 | 1067 | 1011 | 56 | 0 | 94% |
| sound/core | 6 | 6 | 1200 | 1087 | 113 | 0 | 90% |
| net/usb | 5 | 5 | 1023 | 918 | 105 | 0 | 89% |
| sound/pci/hda | 5 | 5 | 1478 | 1005 | 473 | 0 | 67% |
| usb/class | 4 | 4 | 764 | 660 | 104 | 0 | 86% |
| usb/storage | 3 | 3 | 641 | 539 | 102 | 0 | 84% |
| hid/usbhid | 3 | 3 | 705 | 661 | 44 | 0 | 93% |
| input/keyboard | 3 | 3 | 667 | 644 | 23 | 0 | 96% |
| input/serio | 3 | 3 | 520 | 514 | 6 | 0 | 98% |
| input/misc | 3 | 3 | 583 | 573 | 10 | 0 | 98% |
| usb/dwc2 | 2 | 2 | 389 | 345 | 44 | 0 | 88% |
| usb/dwc3 | 2 | 2 | 421 | 383 | 38 | 0 | 90% |
| usb/misc | 2 | 2 | 363 | 326 | 37 | 0 | 89% |
| hid/i2c-hid | 2 | 2 | 430 | 417 | 13 | 0 | 96% |
| hid/intel-ish-hid | 2 | 2 | 367 | 356 | 11 | 0 | 97% |
| input/joystick | 2 | 2 | 419 | 402 | 17 | 0 | 95% |
| i2c/muxes | 2 | 2 | 359 | 333 | 26 | 0 | 92% |
| sound/core/seq | 2 | 2 | 345 | 322 | 23 | 0 | 93% |
| sound/usb | 2 | 2 | 445 | 354 | 91 | 0 | 79% |
| sound/core/oss | 2 | 2 | 370 | 317 | 53 | 0 | 85% |
| drivers/net | 1 | 1 | 269 | 217 | 52 | 0 | 80% |
| net/vmxnet3 | 1 | 1 | 231 | 230 | 1 | 0 | 99% |
| usb/core | 1 | 1 | 366 | 331 | 35 | 0 | 90% |
| usb/common | 1 | 1 | 155 | 154 | 1 | 0 | 99% |
| usb/mtu3 | 1 | 1 | 218 | 186 | 32 | 0 | 85% |
| usb/cdns3 | 1 | 1 | 176 | 166 | 10 | 0 | 94% |
| i2c/algos | 1 | 1 | 247 | 222 | 25 | 0 | 89% |
| sound/usb/caiaq | 1 | 1 | 193 | 162 | 31 | 0 | 83% |
| sound/usb/6fire | 1 | 1 | 197 | 165 | 32 | 0 | 83% |
| sound/usb/usx2y | 1 | 1 | 191 | 165 | 26 | 0 | 86% |
| sound/usb/line6 | 1 | 1 | 198 | 169 | 29 | 0 | 85% |
| sound/usb/hiface | 1 | 1 | 182 | 161 | 21 | 0 | 88% |
| drivers/char | 1 | 1 | 212 | 190 | 22 | 0 | 89% |
| drivers/block | 1 | 1 | 307 | 256 | 51 | 0 | 83% |
| media/usb | 1 | 1 | 312 | 203 | 109 | 0 | 65% |
| **all** | **416** | **415** | **101704** | **88572** | **13132** | **0** | **87%** |

## Work queue, by how many drivers need a symbol

One real implementation unblocks the most driver code per unit of work. `stubdata` symbols are the corrupting class and must become real data, not a function stub. `implemented`/`core` symbols are not listed here - they are done.

| # | symbol | state | drivers | subsystem |
|---|---|---|---|---|
| 1 | `usb_submit_urb` | stubbed | 54 | drivers/bluetooth, drivers/hid, gpu/drm, +17 |
| 2 | `usb_deregister` | stubbed | 46 | drivers/bluetooth, gpu/drm, hid/usbhid, +15 |
| 3 | `usb_register_driver` | stubbed | 46 | drivers/bluetooth, gpu/drm, hid/usbhid, +15 |
| 4 | `usb_free_urb` | stubbed | 45 | drivers/bluetooth, drivers/hid, gpu/drm, +15 |
| 5 | `usb_alloc_urb` | stubbed | 44 | drivers/bluetooth, drivers/hid, gpu/drm, +15 |
| 6 | `usb_kill_urb` | stubbed | 41 | drivers/bluetooth, hid/usbhid, input/joystick, +15 |
| 7 | `usb_control_msg` | stubbed | 40 | drivers/bluetooth, drivers/hid, gpu/drm, +10 |
| 8 | `drm_ioctl` | stubbed | 37 | gpu/drm |
| 9 | `drm_open` | stubbed | 37 | gpu/drm |
| 10 | `drm_poll` | stubbed | 37 | gpu/drm |
| 11 | `drm_read` | stubbed | 37 | gpu/drm |
| 12 | `drm_gem_mmap` | stubbed | 36 | gpu/drm |
| 13 | `__drm_dev_dbg` | stubbed | 35 | gpu/drm |
| 14 | `drm_release` | stubbed | 35 | gpu/drm |
| 15 | `drm_dev_register` | stubbed | 33 | gpu/drm |
| 16 | `drm_atomic_helper_shutdown` | stubbed | 29 | gpu/drm |
| 17 | `drmm_mode_config_init` | stubbed | 29 | gpu/drm |
| 18 | `__devm_drm_dev_alloc` | stubbed | 28 | gpu/drm |
| 19 | `drm_dev_unregister` | stubbed | 28 | gpu/drm |
| 20 | `drm_gem_object_free` | stubbed | 28 | gpu/drm |
| 21 | `drm_mode_config_reset` | stubbed | 28 | gpu/drm |
| 22 | `video_firmware_drivers_only` | stubbed | 27 | gpu/drm |
| 23 | `__dev_change_net_namespace` | stubbed | 26 | net/wireless |
| 24 | `__drm_err` | stubbed | 26 | gpu/drm |
| 25 | `__put_net` | stubbed | 26 | net/wireless |
| 26 | `__sock_create` | stubbed | 26 | net/wireless |
| 27 | `drm_atomic_helper_commit` | stubbed | 26 | gpu/drm |
| 28 | `get_net_ns_by_fd` | stubbed | 26 | net/wireless |
| 29 | `get_net_ns_by_pid` | stubbed | 26 | net/wireless |
| 30 | `i2c_del_adapter` | stubbed | 26 | drivers/hid, drivers/i2c, gpu/drm, +2 |
| 31 | `inet_csk_get_port` | stubbed | 26 | net/wireless |
| 32 | `sock_release` | stubbed | 26 | net/wireless |
| 33 | `__rht_bucket_nested` | stubbed | 25 | net/ethernet, net/wireless |
| 34 | `drm_atomic_helper_disable_plane` | stubbed | 25 | gpu/drm |
| 35 | `drm_atomic_helper_update_plane` | stubbed | 25 | gpu/drm |
| 36 | `ieee80211_unregister_hw` | stubbed | 25 | net/wireless |
| 37 | `rhashtable_insert_slow` | stubbed | 25 | net/ethernet, net/wireless |
| 38 | `rht_bucket_nested` | stubbed | 25 | net/ethernet, net/wireless |
| 39 | `rht_bucket_nested_insert` | stubbed | 25 | net/ethernet, net/wireless |
| 40 | `__skb_gso_segment` | stubbed | 24 | net/ethernet, net/wireless |
| 41 | `drm_atomic_helper_check` | stubbed | 24 | gpu/drm |
| 42 | `drm_atomic_helper_page_flip` | stubbed | 24 | gpu/drm |
| 43 | `drm_atomic_helper_set_config` | stubbed | 24 | gpu/drm |
| 44 | `drm_connector_cleanup` | stubbed | 24 | gpu/drm |
| 45 | `drm_crtc_cleanup` | stubbed | 24 | gpu/drm |
| 46 | `ieee80211_emulate_add_chanctx` | stubbed | 24 | net/wireless |
| 47 | `ieee80211_emulate_change_chanctx` | stubbed | 24 | net/wireless |
| 48 | `ieee80211_emulate_remove_chanctx` | stubbed | 24 | net/wireless |
| 49 | `ieee80211_emulate_switch_vif_chanctx` | stubbed | 24 | net/wireless |
| 50 | `ieee80211_handle_wake_tx_queue` | stubbed | 24 | net/wireless |
| 51 | `ieee80211_register_hw` | stubbed | 24 | net/wireless |
| 52 | `skb_csum_hwoffload_help` | stubbed | 24 | net/wireless |
| 53 | `drm_connector_attach_encoder` | stubbed | 23 | gpu/drm |
| 54 | `drm_gem_handle_create` | stubbed | 23 | gpu/drm |
| 55 | `drm_mode_config_helper_resume` | stubbed | 23 | gpu/drm |
| 56 | `drm_mode_config_helper_suspend` | stubbed | 23 | gpu/drm |
| 57 | `ieee80211_beacon_get_tim` | stubbed | 23 | net/wireless |
| 58 | `page_pool_create` | stubbed | 23 | net/ethernet, net/wireless |
| 59 | `skb_complete_wifi_ack` | stubbed | 23 | net/wireless |
| 60 | `drm_crtc_init_with_planes` | stubbed | 22 | gpu/drm |
| 61 | `drm_helper_probe_single_connector_modes` | stubbed | 22 | gpu/drm |
| 62 | `drm_plane_cleanup` | stubbed | 22 | gpu/drm |
| 63 | `drm_universal_plane_init` | stubbed | 22 | gpu/drm |
| 64 | `rhashtable_free_and_destroy` | stubbed | 22 | net/ethernet, net/wireless |
| 65 | `rhltable_init_noprof` | stubbed | 22 | net/ethernet, net/wireless |
| 66 | `__crypto_memneq` | stubbed | 21 | net/wireless |
| 67 | `__crypto_xor` | stubbed | 21 | net/wireless |
| 68 | `arc4_crypt` | stubbed | 21 | net/wireless |
| 69 | `arc4_setkey` | stubbed | 21 | net/wireless |
| 70 | `crypto_aead_decrypt` | stubbed | 21 | net/wireless |
| 71 | `crypto_aead_encrypt` | stubbed | 21 | net/wireless |
| 72 | `crypto_aead_setauthsize` | stubbed | 21 | net/wireless |
| 73 | `crypto_aead_setkey` | stubbed | 21 | net/wireless |
| 74 | `crypto_alloc_aead` | stubbed | 21 | net/wireless |
| 75 | `crypto_alloc_shash` | stubbed | 21 | net/wireless |
| 76 | `crypto_alloc_skcipher` | stubbed | 21 | net/wireless |
| 77 | `crypto_destroy_tfm` | stubbed | 21 | net/wireless |
| 78 | `crypto_shash_digest` | stubbed | 21 | net/wireless |
| 79 | `crypto_shash_finup` | stubbed | 21 | net/wireless |
| 80 | `crypto_shash_setkey` | stubbed | 21 | net/wireless |
| 81 | `crypto_shash_update` | stubbed | 21 | net/wireless |
| 82 | `crypto_skcipher_decrypt` | stubbed | 21 | net/wireless |
| 83 | `crypto_skcipher_encrypt` | stubbed | 21 | net/wireless |
| 84 | `crypto_skcipher_setkey` | stubbed | 21 | net/wireless |
| 85 | `drm_atomic_helper_check_plane_state` | stubbed | 21 | gpu/drm |
| 86 | `drm_atomic_helper_connector_destroy_state` | stubbed | 21 | gpu/drm |
| 87 | `ieee80211_alloc_hw_nm` | stubbed | 21 | net/wireless |
| 88 | `ieee80211_channel_to_freq_khz` | stubbed | 21 | net/wireless |
| 89 | `ieee80211_free_hw` | stubbed | 21 | net/wireless |
| 90 | `ieee80211_stop_queues` | stubbed | 21 | net/wireless |
| 91 | `ieee80211_wake_queues` | stubbed | 21 | net/wireless |
| 92 | `skb_checksum_help` | stubbed | 21 | net/ethernet, net/wireless |
| 93 | `skb_clone_sk` | stubbed | 21 | net/wireless |
| 94 | `dma_fence_release` | stubbed | 20 | gpu/drm |
| 95 | `drm_gem_object_lookup` | stubbed | 20 | gpu/drm |
| 96 | `ww_mutex_unlock` | stubbed | 20 | gpu/drm |
| 97 | `capable` | stubbed | 19 | drivers/bluetooth, gpu/drm, net/ethernet, +4 |
| 98 | `drm_crtc_send_vblank_event` | stubbed | 19 | gpu/drm |
| 99 | `drm_kms_helper_poll_fini` | stubbed | 19 | gpu/drm |
| 100 | `simple_attr_open` | stubbed | 19 | gpu/drm, input/touchscreen, net/wireless |
| 101 | `usb_autopm_put_interface` | stubbed | 19 | drivers/bluetooth, hid/usbhid, input/mouse, +7 |
| 102 | `usb_set_interface` | stubbed | 19 | drivers/bluetooth, input/joystick, input/mouse, +12 |
| 103 | `acpi_evaluate_object` | stubbed | 18 | drivers/bluetooth, gpu/drm, input/touchscreen, +3 |
| 104 | `drm_atomic_helper_connector_duplicate_state` | stubbed | 18 | gpu/drm |
| 105 | `drm_crtc_vblank_get` | stubbed | 18 | gpu/drm |
| 106 | `drm_crtc_vblank_off` | stubbed | 18 | gpu/drm |
| 107 | `drm_crtc_vblank_on` | stubbed | 18 | gpu/drm |
| 108 | `drm_gem_object_release` | stubbed | 18 | gpu/drm |
| 109 | `drm_vblank_init` | stubbed | 18 | gpu/drm |
| 110 | `netdev_set_num_tc` | stubbed | 18 | net/ethernet |
| 111 | `usb_alloc_coherent` | stubbed | 18 | gpu/drm, hid/usbhid, input/joystick, +7 |
| 112 | `usb_anchor_urb` | stubbed | 18 | drivers/bluetooth, input/joystick, net/usb, +6 |
| 113 | `usb_free_coherent` | stubbed | 18 | gpu/drm, hid/usbhid, input/joystick, +7 |
| 114 | `drm_atomic_helper_connector_reset` | stubbed | 17 | gpu/drm |
| 115 | `drm_connector_init` | stubbed | 17 | gpu/drm |
| 116 | `drm_encoder_cleanup` | stubbed | 17 | gpu/drm |
| 117 | `i2c_add_adapter` | stubbed | 17 | drivers/hid, drivers/i2c, gpu/drm, +1 |
| 118 | `ieee80211_queue_delayed_work` | stubbed | 17 | net/wireless |
| 119 | `page_pool_alloc_frag` | stubbed | 17 | net/ethernet, net/wireless |
| 120 | `usb_autopm_get_interface` | stubbed | 17 | drivers/bluetooth, hid/usbhid, input/mouse, +6 |

_3985 more symbols in `kld/build/census_syms.tsv`._

### By subsystem

- **drivers/bluetooth**: 131 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `capable`(19)
- **drivers/hid**: 49 symbols, top: `usb_submit_urb`(54), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_control_msg`(40), `i2c_del_adapter`(26), `i2c_add_adapter`(17), `usb_interrupt_msg`(9), `devm_led_classdev_register_ext`(8)
- **gpu/drm**: 1413 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_control_msg`(40), `drm_ioctl`(37), `drm_open`(37)
- **hid/usbhid**: 28 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **input/joystick**: 17 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_alloc_coherent`(18)
- **input/mouse**: 32 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **input/touchscreen**: 43 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `simple_attr_open`(19), `usb_autopm_put_interface`(19)
- **media/usb**: 109 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **net/usb**: 65 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **net/wireless**: 1000 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `__dev_change_net_namespace`(26)
- **sound/usb**: 78 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **sound/usb/6fire**: 32 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_bulk_msg`(17), `snd_ctl_new1`(12), `snd_ctl_add`(11)
- **sound/usb/caiaq**: 31 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_bulk_msg`(17)
- **sound/usb/hiface**: 21 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_anchor_urb`(18), `usb_kill_anchored_urbs`(15), `snd_pcm_new`(11)
- **sound/usb/line6**: 29 symbols, top: `usb_submit_urb`(54), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_bulk_msg`(17), `snd_ctl_new1`(12), `snd_ctl_add`(11)
- **sound/usb/usx2y**: 26 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_set_interface`(19), `usb_bulk_msg`(17)
- **usb/class**: 64 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `capable`(19)
- **usb/misc**: 28 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_set_interface`(19)
- **usb/serial**: 118 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `capable`(19)
- **usb/storage**: 62 symbols, top: `usb_submit_urb`(54), `usb_deregister`(46), `usb_register_driver`(46), `usb_free_urb`(45), `usb_alloc_urb`(44), `usb_kill_urb`(41), `usb_control_msg`(40), `usb_autopm_put_interface`(19)
- **drivers/i2c**: 48 symbols, top: `i2c_del_adapter`(26), `i2c_add_adapter`(17), `i2c_transfer`(16), `acpi_get_handle`(14), `i2c_del_driver`(13), `i2c_register_driver`(13), `gpiod_get_value_cansleep`(11), `i2c_smbus_xfer`(7)
- **i2c/busses**: 54 symbols, top: `i2c_del_adapter`(26), `i2c_add_adapter`(17), `gpiod_get_value_cansleep`(11), `virtqueue_get_buf`(10), `__register_virtio_driver`(9), `unregister_virtio_driver`(9), `virtio_reset_device`(9), `virtqueue_kick`(9)
- **net/ethernet**: 668 symbols, top: `i2c_del_adapter`(26), `__rht_bucket_nested`(25), `rhashtable_insert_slow`(25), `rht_bucket_nested`(25), `rht_bucket_nested_insert`(25), `__skb_gso_segment`(24), `page_pool_create`(23), `rhashtable_free_and_destroy`(22)
- **sound/pci/hda**: 170 symbols, top: `capable`(19), `snd_ctl_new1`(12), `snd_ctl_add`(11), `snd_pcm_hw_constraint_minmax`(11), `snd_pcm_new`(11), `snd_pcm_period_elapsed`(11), `snd_pcm_set_ops`(11), `component_unbind_all`(10)
- **usb/core**: 38 symbols, top: `acpi_evaluate_object`(18), `component_del`(10), `component_add`(9), `dma_mmap_attrs`(8), `acpi_check_dsm`(6), `acpi_fetch_acpi_dev`(6), `fwnode_find_reference`(6), `gen_pool_free_owner`(6)
- **usb/host**: 92 symbols, top: `acpi_evaluate_object`(18), `component_del`(10), `component_add`(9), `dma_mmap_attrs`(8), `BUG_func`(7), `debugfs_create_regset32`(7), `__platform_register_drivers`(6), `acpi_check_dsm`(6)
- **hid/i2c-hid**: 13 symbols, top: `i2c_transfer`(16), `i2c_del_driver`(13), `i2c_register_driver`(13), `i2c_transfer_buffer_flags`(4), `acpi_match_device_ids`(3), `i2c_smbus_read_byte`(3), `acpi_device_fix_up_power`(2), `acpi_device_set_power`(1)
- **sound/core**: 75 symbols, top: `pgprot_writecombine`(16), `vmap`(13), `vunmap`(13), `snd_ctl_new1`(12), `snd_ctl_add`(11), `vm_get_page_prot`(11), `snd_device_new`(9), `dma_mmap_attrs`(8)
- **i2c/algos**: 25 symbols, top: `acpi_get_handle`(14), `gpiod_get_value_cansleep`(11), `acpi_fetch_acpi_dev`(6), `pinctrl_lookup_state`(6), `pinctrl_select_state`(6), `gpiod_direction_output`(5), `yield`(5), `acpi_dev_free_resource_list`(4)
- **i2c/muxes**: 23 symbols, top: `i2c_del_driver`(13), `i2c_register_driver`(13), `i2c_put_adapter`(4), `i2c_smbus_write_byte_data`(4), `device_get_child_node_count`(3), `devm_gpiod_get_index`(3), `handle_nested_irq`(3), `i2c_get_adapter`(3)
- **drivers/net**: 52 symbols, top: `xdp_convert_zc_to_xdp_frame`(12), `netif_tx_lock`(11), `netif_tx_unlock`(11), `virtqueue_get_buf`(10), `__register_virtio_driver`(9), `iov_iter_extract_pages`(9), `unregister_virtio_driver`(9), `virtio_reset_device`(9)
- **net/vmxnet3**: 2 symbols, top: `xdp_convert_zc_to_xdp_frame`(12), `page_pool_alloc_pages`(10)
- **sound/soc/sof**: 162 symbols, top: `snd_ctl_new1`(12), `__auxiliary_device_add`(11), `auxiliary_device_init`(11), `gpiod_get_value_cansleep`(11), `snd_ctl_add`(11), `snd_pcm_hw_constraint_minmax`(11), `snd_pcm_new`(11), `snd_pcm_period_elapsed`(11)
- **input/keyboard**: 17 symbols, top: `gpiod_get_value_cansleep`(11), `dmi_match`(4), `driver_find`(4), `gpiod_to_irq`(4), `device_get_child_node_count`(3), `devm_gpio_request_one`(3), `gpio_to_desc`(3), `gpiod_get_value`(3)
- **drivers/block**: 55 symbols, top: `virtqueue_get_buf`(10), `__register_virtio_driver`(9), `iov_iter_extract_pages`(9), `unregister_virtio_driver`(9), `virtio_reset_device`(9), `virtqueue_kick`(9), `virtio_check_driver_offered_feature`(8), `d_path`(6)
- **drivers/char**: 22 symbols, top: `virtqueue_get_buf`(10), `__register_virtio_driver`(9), `unregister_virtio_driver`(9), `virtio_reset_device`(9), `virtqueue_kick`(9), `virtio_check_driver_offered_feature`(8), `nonseekable_open`(6), `virtqueue_add_inbuf`(5)
- **drivers/virtio**: 99 symbols, top: `virtqueue_get_buf`(10), `__register_virtio_driver`(9), `unregister_virtio_driver`(9), `virtio_reset_device`(9), `virtqueue_kick`(9), `virtio_check_driver_offered_feature`(8), `release_resource`(6), `virtqueue_add_sgs`(6)
- **sound/core/oss**: 41 symbols, top: `snd_info_free_entry`(8), `snd_ctl_find_id`(7), `snd_info_register`(7), `nonseekable_open`(6), `snd_pcm_format_width`(6), `snd_card_file_add`(5), `snd_card_file_remove`(5), `snd_ctl_notify`(5)
- **sound/core/seq**: 23 symbols, top: `snd_info_free_entry`(8), `snd_info_register`(7), `__copy_overflow`(6), `snd_device_alloc`(5), `snd_register_device`(5), `snd_unregister_device`(5), `rep_stos_alternative`(4), `snd_info_create_module_entry`(4)
- **usb/dwc2**: 44 symbols, top: `devm_platform_get_and_ioremap_resource`(8), `debugfs_create_regset32`(7), `usb_get_dr_mode`(3), `usb_get_role_switch_default_mode`(3), `usb_role_switch_get_drvdata`(3), `usb_role_switch_register`(3), `usb_role_switch_unregister`(3), `reset_control_assert`(2)
- **drivers/input**: 6 symbols, top: `led_classdev_register_ext`(7), `led_classdev_unregister`(7), `__copy_overflow`(6), `cdev_device_add`(4), `cdev_device_del`(4), `rep_stos_alternative`(4)
- **input/misc**: 10 symbols, top: `BUG_func`(7), `gpiod_to_irq`(4), `kstrndup`(4), `misc_deregister`(3), `misc_register`(3), `desc_to_gpio`(2), `gpiod_count`(2), `gpiod_get_index`(2)
- **usb/dwc3**: 38 symbols, top: `debugfs_create_regset32`(7), `guid_parse`(5), `platform_get_irq_byname_optional`(5), `pinctrl_pm_select_default_state`(4), `pinctrl_pm_select_sleep_state`(4), `usb_get_dr_mode`(3), `usb_get_role_switch_default_mode`(3), `usb_role_switch_get_drvdata`(3)
- **usb/mtu3**: 32 symbols, top: `debugfs_create_regset32`(7), `clk_bulk_disable`(5), `clk_bulk_unprepare`(5), `platform_get_irq_byname_optional`(5), `clk_bulk_enable`(4), `clk_bulk_prepare`(4), `devm_platform_ioremap_resource_byname`(4), `usb_get_dr_mode`(3)
- **hid/intel-ish-hid**: 11 symbols, top: `pci_reset_function`(5), `pci_dev_present`(4), `clflush_cache_range`(1), `ishtp_bus_remove_all_clients`(1), `ishtp_device_init`(1), `ishtp_recv`(1), `ishtp_reset_compl_handler`(1), `ishtp_reset_handler`(1)
- **usb/cdns3**: 10 symbols, top: `platform_get_irq_byname`(5), `platform_get_irq_byname_optional`(5), `devm_platform_ioremap_resource_byname`(4), `platform_get_resource_byname`(3), `cdns_init`(1), `cdns_power_is_lost`(1), `cdns_remove`(1), `cdns_resume`(1)
- **input/serio**: 5 symbols, top: `driver_find`(4), `pm_suspend_default_s2idle`(1), `pnp_get_resource`(1), `pnp_register_driver`(1), `pnp_unregister_driver`(1)
- **usb/common**: 1 symbols, top: `fwnode_property_match_property_string`(1)

## Drivers, closest to usable first

A driver is close when it builds, nothing is missing, and few symbols are stubbed. `real/needed` is the real coverage; stubbed is the remaining work for that driver. A row with `needed=0` measured nothing (the pinned config compiled every object to nothing, or it is a helper with no external use); it is listed separately below and is not counted here.

| driver | build | subsystem | needed | real | stubbed | stubdata | missing | coverage |
|---|---|---|---|---|---|---|---|---|
| hid-multitouch | ok | drivers/hid | 253 | 253 | 0 | 0 | 0 | 100% |
| hid | ok | drivers/hid | 245 | 245 | 0 | 0 | 0 | 100% |
| hid-generic | ok | drivers/hid | 245 | 245 | 0 | 0 | 0 | 100% |
| hid-ite | ok | drivers/hid | 245 | 245 | 0 | 0 | 0 | 100% |
| atl1e | ok | drivers/net/ethernet/atheros/atl1e | 220 | 220 | 0 | 0 | 0 | 100% |
| atl2 | ok | drivers/net/ethernet/atheros/atlx | 210 | 210 | 0 | 0 | 0 | 100% |
| qla3xxx | ok | drivers/net/ethernet/qlogic | 210 | 210 | 0 | 0 | 0 | 100% |
| natsemi | ok | drivers/net/ethernet/natsemi | 209 | 209 | 0 | 0 | 0 | 100% |
| ff-memless | ok | drivers/input | 197 | 197 | 0 | 0 | 0 | 100% |
| sparse-keymap | ok | drivers/input | 197 | 197 | 0 | 0 | 0 | 100% |
| input-core | ok | drivers/input | 196 | 196 | 0 | 0 | 0 | 100% |
| sc92031 | ok | drivers/net/ethernet/silan | 196 | 196 | 0 | 0 | 0 | 100% |
| ns83820 | ok | drivers/net/ethernet/natsemi | 193 | 193 | 0 | 0 | 0 | 100% |
| acenic | ok | drivers/net/ethernet/alteon | 188 | 188 | 0 | 0 | 0 | 100% |
| ne2k-pci | ok | drivers/net/ethernet/8390 | 185 | 185 | 0 | 0 | 0 | 100% |
| virtio_ring | ok | drivers/virtio | 163 | 163 | 0 | 0 | 0 | 100% |
| libps2 | ok | drivers/input/serio | 157 | 157 | 0 | 0 | 0 | 100% |
| drm_dp_aux_bus | ok | drivers/gpu/drm/display | 155 | 155 | 0 | 0 | 0 | 100% |
| matrix-keymap | ok | drivers/input | 151 | 151 | 0 | 0 | 0 | 100% |
| i2c-boardinfo | ok | drivers/i2c | 150 | 150 | 0 | 0 | 0 | 100% |
| drm_display_helper | ok | drivers/gpu/drm/display | 149 | 149 | 0 | 0 | 0 | 100% |
| snd-sof-intel-hda | ok | sound/soc/sof/intel | 149 | 149 | 0 | 0 | 0 | 100% |
| hid-logitech-dj | ok | drivers/hid | 249 | 248 | 1 | 0 | 0 | 99% |
| hid-apple | ok | drivers/hid | 248 | 247 | 1 | 0 | 0 | 99% |
| hid-microsoft | ok | drivers/hid | 247 | 246 | 1 | 0 | 0 | 99% |
| vmxnet3 | ok | drivers/net/vmxnet3 | 231 | 230 | 1 | 0 | 0 | 99% |
| atl1c | ok | drivers/net/ethernet/atheros/atl1c | 230 | 229 | 1 | 0 | 0 | 99% |
| alx | ok | drivers/net/ethernet/atheros/alx | 226 | 225 | 1 | 0 | 0 | 99% |
| igbvf | ok | drivers/net/ethernet/intel/igbvf | 220 | 219 | 1 | 0 | 0 | 99% |
| atl1 | ok | drivers/net/ethernet/atheros/atlx | 218 | 217 | 1 | 0 | 0 | 99% |
| typhoon | ok | drivers/net/ethernet/3com | 216 | 215 | 1 | 0 | 0 | 99% |
| via-velocity | ok | drivers/net/ethernet/via | 215 | 214 | 1 | 0 | 0 | 99% |
| dmfe | ok | drivers/net/ethernet/dec/tulip | 204 | 203 | 1 | 0 | 0 | 99% |
| pcspkr | ok | drivers/input/misc | 201 | 200 | 1 | 0 | 0 | 99% |
| tehuti | ok | drivers/net/ethernet/tehuti | 199 | 198 | 1 | 0 | 0 | 99% |
| intel-ishtp | ok | drivers/hid/intel-ish-hid | 176 | 175 | 1 | 0 | 0 | 99% |
| pci-quirks | ok | drivers/usb/host | 169 | 168 | 1 | 0 | 0 | 99% |
| serio | ok | drivers/input/serio | 161 | 160 | 1 | 0 | 0 | 99% |
| dwc2_pci | ok | drivers/usb/dwc2 | 160 | 159 | 1 | 0 | 0 | 99% |
| macb_pci | ok | drivers/net/ethernet/cadence | 159 | 158 | 1 | 0 | 0 | 99% |
| virtio | ok | drivers/virtio | 159 | 158 | 1 | 0 | 0 | 99% |
| usb-common | ok | drivers/usb/common | 155 | 154 | 1 | 0 | 0 | 99% |
| uhid | ok | drivers/hid | 256 | 254 | 2 | 0 | 0 | 99% |
| hid-sensor-hub | ok | drivers/hid | 253 | 251 | 2 | 0 | 0 | 99% |
| hid-lenovo | ok | drivers/hid | 251 | 249 | 2 | 0 | 0 | 99% |
| hid-elan | ok | drivers/hid | 248 | 246 | 2 | 0 | 0 | 99% |
| ixgbevf | ok | drivers/net/ethernet/intel/ixgbevf | 247 | 245 | 2 | 0 | 0 | 99% |
| octeon_ep | ok | drivers/net/ethernet/marvell/octeon_ep | 246 | 244 | 2 | 0 | 0 | 99% |
| forcedeth | ok | drivers/net/ethernet/nvidia | 228 | 226 | 2 | 0 | 0 | 99% |
| skge | ok | drivers/net/ethernet/marvell | 225 | 223 | 2 | 0 | 0 | 99% |
| e1000 | ok | drivers/net/ethernet/intel/e1000 | 221 | 219 | 2 | 0 | 0 | 99% |
| joydev | ok | drivers/input | 215 | 213 | 2 | 0 | 0 | 99% |
| dwc-xlgmac | ok | drivers/net/ethernet/synopsys | 214 | 212 | 2 | 0 | 0 | 99% |
| tulip | ok | drivers/net/ethernet/dec/tulip | 205 | 203 | 2 | 0 | 0 | 99% |
| iforce | ok | drivers/input/joystick/iforce | 203 | 201 | 2 | 0 | 0 | 99% |
| input-leds | ok | drivers/input | 198 | 196 | 2 | 0 | 0 | 98% |
| pcnet32 | ok | drivers/net/ethernet/amd | 180 | 178 | 2 | 0 | 0 | 98% |
| elan_i2c | ok | drivers/input/mouse | 159 | 157 | 2 | 0 | 0 | 98% |
| i2c-isch | ok | drivers/i2c/busses | 159 | 157 | 2 | 0 | 0 | 98% |
| usb-serial-simple | ok | drivers/usb/serial | 151 | 149 | 2 | 0 | 0 | 98% |
| i2c-hid | ok | drivers/hid/i2c-hid | 268 | 265 | 3 | 0 | 0 | 98% |
| bnx2 | ok | drivers/net/ethernet/broadcom | 247 | 244 | 3 | 0 | 0 | 98% |
| cxgb4vf | ok | drivers/net/ethernet/chelsio/cxgb4vf | 233 | 230 | 3 | 0 | 0 | 98% |
| cxgb | ok | drivers/net/ethernet/chelsio/cxgb | 221 | 218 | 3 | 0 | 0 | 98% |
| evdev | ok | drivers/input | 219 | 216 | 3 | 0 | 0 | 98% |
| uinput | ok | drivers/input/misc | 214 | 211 | 3 | 0 | 0 | 98% |
| mousedev | ok | drivers/input | 213 | 210 | 3 | 0 | 0 | 98% |
| novatek-nvt-ts | ok | drivers/input/touchscreen | 205 | 202 | 3 | 0 | 0 | 98% |
| i2c-ismt | ok | drivers/i2c/busses | 176 | 173 | 3 | 0 | 0 | 98% |
| gemini | ok | drivers/net/ethernet/cortina | 168 | 165 | 3 | 0 | 0 | 98% |
| i2c-amd8111 | ok | drivers/i2c/busses | 161 | 158 | 3 | 0 | 0 | 98% |
| i2c-sis96x | ok | drivers/i2c/busses | 161 | 158 | 3 | 0 | 0 | 98% |
| btbcm | ok | drivers/bluetooth | 157 | 154 | 3 | 0 | 0 | 98% |
| hid-nintendo | ok | drivers/hid | 262 | 258 | 4 | 0 | 0 | 98% |
| hid-google-hammer | ok | drivers/hid | 258 | 254 | 4 | 0 | 0 | 98% |
| hid-uclogic | ok | drivers/hid | 252 | 248 | 4 | 0 | 0 | 98% |
| sky2 | ok | drivers/net/ethernet/marvell | 250 | 246 | 4 | 0 | 0 | 98% |
| netxen_nic | ok | drivers/net/ethernet/qlogic/netxen | 248 | 244 | 4 | 0 | 0 | 98% |
| atkbd | ok | drivers/input/keyboard | 219 | 215 | 4 | 0 | 0 | 98% |
| jme | ok | drivers/net/ethernet | 219 | 215 | 4 | 0 | 0 | 98% |
| raydium_i2c_ts | ok | drivers/input/touchscreen | 211 | 207 | 4 | 0 | 0 | 98% |
| ilitek_ts_i2c | ok | drivers/input/touchscreen | 206 | 202 | 4 | 0 | 0 | 98% |
| i2c-viapro | ok | drivers/i2c/busses | 170 | 166 | 4 | 0 | 0 | 97% |
| i2c-ali15x3 | ok | drivers/i2c/busses | 167 | 163 | 4 | 0 | 0 | 97% |
| i2c-nforce2 | ok | drivers/i2c/busses | 163 | 159 | 4 | 0 | 0 | 97% |
| panel-simple | ok | drivers/gpu/drm/panel | 161 | 157 | 4 | 0 | 0 | 97% |
| snd-hrtimer | ok | sound/core | 158 | 154 | 4 | 0 | 0 | 97% |
| snd-seq-dummy | ok | sound/core/seq | 154 | 150 | 4 | 0 | 0 | 97% |
| usb_debug | ok | drivers/usb/serial | 153 | 149 | 4 | 0 | 0 | 97% |
| 8139cp | ok | drivers/net/ethernet/realtek | 219 | 214 | 5 | 0 | 0 | 97% |
| sis190 | ok | drivers/net/ethernet/sis | 215 | 210 | 5 | 0 | 0 | 97% |
| gpio_keys_polled | ok | drivers/input/keyboard | 210 | 205 | 5 | 0 | 0 | 97% |
| epic100 | ok | drivers/net/ethernet/smsc | 208 | 203 | 5 | 0 | 0 | 97% |
| synaptics_i2c | ok | drivers/input/mouse | 207 | 202 | 5 | 0 | 0 | 97% |
| sis900 | ok | drivers/net/ethernet/sis | 205 | 200 | 5 | 0 | 0 | 97% |
| starfire | ok | drivers/net/ethernet/adaptec | 205 | 200 | 5 | 0 | 0 | 97% |
| i8042 | ok | drivers/input/serio | 202 | 197 | 5 | 0 | 0 | 97% |
| fealnx | ok | drivers/net/ethernet | 199 | 194 | 5 | 0 | 0 | 97% |
| i2c-pca-platform | ok | drivers/i2c/busses | 172 | 167 | 5 | 0 | 0 | 97% |
| rtw88_8723de | ok | drivers/net/wireless/realtek/rtw88 | 156 | 151 | 5 | 0 | 0 | 96% |
| rtw88_8821ce | ok | drivers/net/wireless/realtek/rtw88 | 156 | 151 | 5 | 0 | 0 | 96% |
| rtw88_8822be | ok | drivers/net/wireless/realtek/rtw88 | 156 | 151 | 5 | 0 | 0 | 96% |
| rtw88_8822ce | ok | drivers/net/wireless/realtek/rtw88 | 156 | 151 | 5 | 0 | 0 | 96% |
| hid-playstation | ok | drivers/hid | 255 | 249 | 6 | 0 | 0 | 97% |
| via-rhine | ok | drivers/net/ethernet/via | 229 | 223 | 6 | 0 | 0 | 97% |
| atmel_mxt_ts | ok | drivers/input/touchscreen | 220 | 214 | 6 | 0 | 0 | 97% |
| 8139too | ok | drivers/net/ethernet/realtek | 214 | 208 | 6 | 0 | 0 | 97% |
| sundance | ok | drivers/net/ethernet/dlink | 209 | 203 | 6 | 0 | 0 | 97% |
| hamachi | ok | drivers/net/ethernet/packetengines | 191 | 185 | 6 | 0 | 0 | 96% |
| i2c-atr | ok | drivers/i2c | 169 | 163 | 6 | 0 | 0 | 96% |
| soc_button_array | ok | drivers/input/misc | 168 | 162 | 6 | 0 | 0 | 96% |
| i2c-gpio | ok | drivers/i2c/busses | 165 | 159 | 6 | 0 | 0 | 96% |
| drm_exec | ok | drivers/gpu/drm | 156 | 150 | 6 | 0 | 0 | 96% |
| r8169 | ok | drivers/net/ethernet/realtek | 310 | 303 | 7 | 0 | 0 | 97% |
| fm10k | ok | drivers/net/ethernet/intel/fm10k | 275 | 268 | 7 | 0 | 0 | 97% |
| hid-logitech-hidpp | ok | drivers/hid | 269 | 262 | 7 | 0 | 0 | 97% |
| hid-asus | ok | drivers/hid | 257 | 250 | 7 | 0 | 0 | 97% |
| hid-steam | ok | drivers/hid | 257 | 250 | 7 | 0 | 0 | 97% |
| hideep | ok | drivers/input/touchscreen | 215 | 208 | 7 | 0 | 0 | 96% |
| dwc3-pci | ok | drivers/usb/dwc3 | 185 | 178 | 7 | 0 | 0 | 96% |
| btmrvl | ok | drivers/bluetooth | 183 | 176 | 7 | 0 | 0 | 96% |
| i2c-piix4 | ok | drivers/i2c/busses | 178 | 171 | 7 | 0 | 0 | 96% |
| i2c-designware-platform | ok | drivers/i2c/busses | 174 | 167 | 7 | 0 | 0 | 95% |
| i2c-designware-pci | ok | drivers/i2c/busses | 171 | 164 | 7 | 0 | 0 | 95% |
| drm_suballoc_helper | ok | drivers/gpu/drm | 163 | 156 | 7 | 0 | 0 | 95% |
| snd-sof-acpi | ok | sound/soc/sof | 162 | 155 | 7 | 0 | 0 | 95% |
| ath3k | ok | drivers/bluetooth | 159 | 152 | 7 | 0 | 0 | 95% |
| drm_ttm_helper | ok | drivers/gpu/drm | 156 | 149 | 7 | 0 | 0 | 95% |
| atlantic | ok | drivers/net/ethernet/aquantia/atlantic | 266 | 258 | 8 | 0 | 0 | 96% |
| be2net | ok | drivers/net/ethernet/emulex/benet | 261 | 253 | 8 | 0 | 0 | 96% |
| hid-sony | ok | drivers/hid | 256 | 248 | 8 | 0 | 0 | 96% |
| psmouse | ok | drivers/input/mouse | 244 | 236 | 8 | 0 | 0 | 96% |
| usbmouse | ok | drivers/hid/usbhid | 206 | 198 | 8 | 0 | 0 | 96% |
| panel-edp | ok | drivers/gpu/drm/panel | 169 | 161 | 8 | 0 | 0 | 95% |
| i2c-mux | ok | drivers/i2c | 167 | 159 | 8 | 0 | 0 | 95% |
| drm_mipi_dsi | ok | drivers/gpu/drm | 165 | 157 | 8 | 0 | 0 | 95% |
| btrtl | ok | drivers/bluetooth | 163 | 155 | 8 | 0 | 0 | 95% |
| wacom | ok | drivers/hid | 272 | 263 | 9 | 0 | 0 | 96% |
| e100 | ok | drivers/net/ethernet/intel | 229 | 220 | 9 | 0 | 0 | 96% |
| usbkbd | ok | drivers/hid/usbhid | 209 | 200 | 9 | 0 | 0 | 95% |
| appletouch | ok | drivers/input/mouse | 208 | 199 | 9 | 0 | 0 | 95% |
| virtio_input | ok | drivers/virtio | 207 | 198 | 9 | 0 | 0 | 95% |
| p54pci | ok | drivers/net/wireless/intersil/p54 | 201 | 192 | 9 | 0 | 0 | 95% |
| i2c-dev | ok | drivers/i2c | 171 | 162 | 9 | 0 | 0 | 94% |
| i2c-smbus | ok | drivers/i2c | 165 | 156 | 9 | 0 | 0 | 94% |
| ath9k_hw | ok | drivers/net/wireless/ath/ath9k | 164 | 155 | 9 | 0 | 0 | 94% |
| igc | ok | drivers/net/ethernet/intel/igc | 307 | 297 | 10 | 0 | 0 | 96% |
| cyapatp | ok | drivers/input/mouse | 236 | 226 | 10 | 0 | 0 | 95% |
| usbtouchscreen | ok | drivers/input/touchscreen | 211 | 201 | 10 | 0 | 0 | 95% |
| btintel_pcie | ok | drivers/bluetooth | 199 | 189 | 10 | 0 | 0 | 94% |
| gianfar_driver | ok | drivers/net/ethernet/freescale | 194 | 184 | 10 | 0 | 0 | 94% |
| intel-ish-ipc | ok | drivers/hid/intel-ish-hid | 191 | 181 | 10 | 0 | 0 | 94% |
| i2c-ocores | ok | drivers/i2c/busses | 187 | 177 | 10 | 0 | 0 | 94% |
| snd-timer | ok | sound/core | 181 | 171 | 10 | 0 | 0 | 94% |
| cdns3 | ok | drivers/usb/cdns3 | 176 | 166 | 10 | 0 | 0 | 94% |
| btqca | ok | drivers/bluetooth | 167 | 157 | 10 | 0 | 0 | 94% |
| i2c-hid-acpi | ok | drivers/hid/i2c-hid | 162 | 152 | 10 | 0 | 0 | 93% |
| ena | ok | drivers/net/ethernet/amazon/ena | 278 | 267 | 11 | 0 | 0 | 96% |
| gve | ok | drivers/net/ethernet/google/gve | 270 | 259 | 11 | 0 | 0 | 95% |
| synaptics_usb | ok | drivers/input/mouse | 210 | 199 | 11 | 0 | 0 | 94% |
| thunder_bgx | ok | drivers/net/ethernet/cavium/thunder | 183 | 172 | 11 | 0 | 0 | 93% |
| ehci-pci | ok | drivers/usb/host | 174 | 163 | 11 | 0 | 0 | 93% |
| i2c-virtio | ok | drivers/i2c/busses | 167 | 156 | 11 | 0 | 0 | 93% |
| ums-realtek | ok | drivers/usb/storage | 161 | 150 | 11 | 0 | 0 | 93% |
| ir-usb | ok | drivers/usb/serial | 160 | 149 | 11 | 0 | 0 | 93% |
| bcm5974 | ok | drivers/input/mouse | 210 | 198 | 12 | 0 | 0 | 94% |
| i2c-mux-pca954x | ok | drivers/i2c/muxes | 184 | 172 | 12 | 0 | 0 | 93% |
| cdc-wdm | ok | drivers/usb/class | 174 | 162 | 12 | 0 | 0 | 93% |
| snd-hwdep | ok | sound/core | 171 | 159 | 12 | 0 | 0 | 92% |
| snd-sof-pci | ok | sound/soc/sof | 171 | 159 | 12 | 0 | 0 | 92% |
| cdc_eem | ok | drivers/net/usb | 169 | 157 | 12 | 0 | 0 | 92% |
| drm_gpuvm | ok | drivers/gpu/drm | 168 | 156 | 12 | 0 | 0 | 92% |
| liquidio | ok | drivers/net/ethernet/cavium/liquidio | 279 | 266 | 13 | 0 | 0 | 95% |
| qlcnic | ok | drivers/net/ethernet/qlogic/qlcnic | 272 | 259 | 13 | 0 | 0 | 95% |
| hid-cp2112 | ok | drivers/hid | 269 | 256 | 13 | 0 | 0 | 95% |
| mana | ok | drivers/net/ethernet/microsoft/mana | 263 | 250 | 13 | 0 | 0 | 95% |
| edt-ft5x06 | ok | drivers/input/touchscreen | 229 | 216 | 13 | 0 | 0 | 94% |
| ohci-pci | ok | drivers/usb/host | 168 | 155 | 13 | 0 | 0 | 92% |
| mos7840 | ok | drivers/usb/serial | 165 | 152 | 13 | 0 | 0 | 92% |
| rtw89_8852be | ok | drivers/net/wireless/realtek/rtw89 | 164 | 151 | 13 | 0 | 0 | 92% |
| rtw89_8852ce | ok | drivers/net/wireless/realtek/rtw89 | 164 | 151 | 13 | 0 | 0 | 92% |
| gpio_keys | ok | drivers/input/keyboard | 238 | 224 | 14 | 0 | 0 | 94% |
| i2c-mux-gpio | ok | drivers/i2c/muxes | 175 | 161 | 14 | 0 | 0 | 92% |
| virtio_mmio | ok | drivers/virtio | 174 | 160 | 14 | 0 | 0 | 91% |
| ark3116 | ok | drivers/usb/serial | 166 | 152 | 14 | 0 | 0 | 91% |
| mos7720 | ok | drivers/usb/serial | 163 | 149 | 14 | 0 | 0 | 91% |
| igb | ok | drivers/net/ethernet/intel/igb | 280 | 265 | 15 | 0 | 0 | 94% |
| xpad | ok | drivers/input/joystick | 216 | 201 | 15 | 0 | 0 | 93% |
| snd-rawmidi | ok | sound/core | 189 | 174 | 15 | 0 | 0 | 92% |
| libertas_tf | ok | drivers/net/wireless/marvell/libertas_tf | 182 | 167 | 15 | 0 | 0 | 91% |
| rsi_usb | ok | drivers/net/wireless/rsi | 181 | 166 | 15 | 0 | 0 | 91% |
| f81534 | ok | drivers/usb/serial | 171 | 156 | 15 | 0 | 0 | 91% |
| keyspan | ok | drivers/usb/serial | 166 | 151 | 15 | 0 | 0 | 90% |
| cxgb3 | ok | drivers/net/ethernet/chelsio/cxgb3 | 270 | 254 | 16 | 0 | 0 | 94% |
| r6040 | ok | drivers/net/ethernet/rdc | 219 | 203 | 16 | 0 | 0 | 92% |
| rtw89_pci | ok | drivers/net/wireless/realtek/rtw89 | 212 | 196 | 16 | 0 | 0 | 92% |
| snd-mixer-oss | ok | sound/core/oss | 171 | 155 | 16 | 0 | 0 | 90% |
| usb_wwan | ok | drivers/usb/serial | 167 | 151 | 16 | 0 | 0 | 90% |
| option | ok | drivers/usb/serial | 166 | 150 | 16 | 0 | 0 | 90% |
| qcserial | ok | drivers/usb/serial | 165 | 149 | 16 | 0 | 0 | 90% |
| goodix_ts | ok | drivers/input/touchscreen | 235 | 218 | 17 | 0 | 0 | 92% |
| uhci-hcd | ok | drivers/usb/host | 200 | 183 | 17 | 0 | 0 | 91% |
| ohci-hcd | ok | drivers/usb/host | 194 | 177 | 17 | 0 | 0 | 91% |
| hci_vhci | ok | drivers/bluetooth | 193 | 176 | 17 | 0 | 0 | 91% |
| virt_wifi | ok | drivers/net/wireless/virtual | 183 | 166 | 17 | 0 | 0 | 90% |
| bfusb | ok | drivers/bluetooth | 178 | 161 | 17 | 0 | 0 | 90% |
| rndis_host | ok | drivers/net/usb | 177 | 160 | 17 | 0 | 0 | 90% |
| btsdio | ok | drivers/bluetooth | 175 | 158 | 17 | 0 | 0 | 90% |
| ch341 | ok | drivers/usb/serial | 169 | 152 | 17 | 0 | 0 | 89% |
| hinic | ok | drivers/net/ethernet/huawei/hinic | 266 | 248 | 18 | 0 | 0 | 93% |
| mv643xx_eth | ok | drivers/net/ethernet/marvell | 229 | 211 | 18 | 0 | 0 | 92% |
| usbtest | ok | drivers/usb/misc | 184 | 166 | 18 | 0 | 0 | 90% |
| virtio_bt | ok | drivers/bluetooth | 174 | 156 | 18 | 0 | 0 | 89% |
| bpa10x | ok | drivers/bluetooth | 171 | 153 | 18 | 0 | 0 | 89% |
| snd | ok | sound/core | 231 | 212 | 19 | 0 | 0 | 91% |
| mwifiex_pcie | ok | drivers/net/wireless/marvell/mwifiex | 225 | 206 | 19 | 0 | 0 | 91% |
| snd-seq | ok | sound/core/seq | 191 | 172 | 19 | 0 | 0 | 90% |
| iowarrior | ok | drivers/usb/misc | 179 | 160 | 19 | 0 | 0 | 89% |
| usblp | ok | drivers/usb/class | 177 | 158 | 19 | 0 | 0 | 89% |
| cp210x | ok | drivers/usb/serial | 171 | 152 | 19 | 0 | 0 | 88% |
| pl2303 | ok | drivers/usb/serial | 169 | 150 | 19 | 0 | 0 | 88% |
| i2c-i801 | ok | drivers/i2c/busses | 203 | 183 | 20 | 0 | 0 | 90% |
| e1000e | ok | drivers/net/ethernet/intel/e1000e | 394 | 373 | 21 | 0 | 0 | 94% |
| usbnet | ok | drivers/net/usb | 299 | 278 | 21 | 0 | 0 | 92% |
| libertas | ok | drivers/net/wireless/marvell/libertas | 231 | 210 | 21 | 0 | 0 | 90% |
| rt2x00lib | ok | drivers/net/wireless/ralink/rt2x00 | 197 | 176 | 21 | 0 | 0 | 89% |
| btintel | ok | drivers/bluetooth | 183 | 162 | 21 | 0 | 0 | 88% |
| snd-usb-hiface | ok | sound/usb/hiface | 182 | 161 | 21 | 0 | 0 | 88% |
| cdc_ether | ok | drivers/net/usb | 174 | 153 | 21 | 0 | 0 | 87% |
| f81232 | ok | drivers/usb/serial | 174 | 153 | 21 | 0 | 0 | 87% |
| iavf | ok | drivers/net/ethernet/intel/iavf | 272 | 250 | 22 | 0 | 0 | 91% |
| ngbe | ok | drivers/net/ethernet/wangxun/ngbe | 256 | 234 | 22 | 0 | 0 | 91% |
| virtio_console | ok | drivers/char | 212 | 190 | 22 | 0 | 0 | 89% |
| virtio_balloon | ok | drivers/virtio | 194 | 172 | 22 | 0 | 0 | 88% |
| ftdi_sio | ok | drivers/usb/serial | 179 | 157 | 22 | 0 | 0 | 87% |
| sierra | ok | drivers/usb/serial | 175 | 153 | 22 | 0 | 0 | 87% |
| macb | ok | drivers/net/ethernet/cadence | 253 | 230 | 23 | 0 | 0 | 90% |
| wcn36xx | ok | drivers/net/wireless/ath/wcn36xx | 212 | 189 | 23 | 0 | 0 | 89% |
| snd-usbmidi-lib | ok | sound/usb | 189 | 166 | 23 | 0 | 0 | 87% |
| vgem | ok | drivers/gpu/drm/vgem | 186 | 163 | 23 | 0 | 0 | 87% |
| bnx2x | ok | drivers/net/ethernet/broadcom/bnx2x | 298 | 274 | 24 | 0 | 0 | 91% |
| i2c-core | ok | drivers/i2c | 245 | 221 | 24 | 0 | 0 | 90% |
| rtlwifi | ok | drivers/net/wireless/realtek/rtlwifi | 202 | 178 | 24 | 0 | 0 | 88% |
| rsi_sdio | ok | drivers/net/wireless/rsi | 188 | 164 | 24 | 0 | 0 | 87% |
| mwifiex_usb | ok | drivers/net/wireless/marvell/mwifiex | 187 | 163 | 24 | 0 | 0 | 87% |
| i2c-algo-bit | ok | drivers/i2c/algos | 247 | 222 | 25 | 0 | 0 | 89% |
| xhci-hcd | ok | drivers/usb/host | 241 | 216 | 25 | 0 | 0 | 89% |
| wilc1000 | ok | drivers/net/wireless/microchip/wilc1000 | 216 | 191 | 25 | 0 | 0 | 88% |
| usbtmc | ok | drivers/usb/class | 194 | 169 | 25 | 0 | 0 | 87% |
| rtl8192se | ok | drivers/net/wireless/realtek/rtlwifi/rtl8192se | 192 | 167 | 25 | 0 | 0 | 86% |
| p54usb | ok | drivers/net/wireless/intersil/p54 | 191 | 166 | 25 | 0 | 0 | 86% |
| iwlwifi | ok | drivers/net/wireless/intel/iwlwifi | 429 | 403 | 26 | 0 | 0 | 93% |
| snd-usb-usx2y | ok | sound/usb/usx2y | 191 | 165 | 26 | 0 | 0 | 86% |
| btmtk | ok | drivers/bluetooth | 189 | 163 | 26 | 0 | 0 | 86% |
| sun4i-drm | ok | drivers/gpu/drm/sun4i | 181 | 155 | 26 | 0 | 0 | 85% |
| hci_uart | ok | drivers/bluetooth | 180 | 154 | 26 | 0 | 0 | 85% |
| usbhid | ok | drivers/hid/usbhid | 290 | 263 | 27 | 0 | 0 | 90% |
| wl1251 | ok | drivers/net/wireless/ti/wl1251 | 207 | 180 | 27 | 0 | 0 | 86% |
| hns3 | ok | drivers/net/ethernet/hisilicon/hns3 | 270 | 242 | 28 | 0 | 0 | 89% |
| ofdrm | ok | drivers/gpu/drm/tiny | 183 | 155 | 28 | 0 | 0 | 84% |
| iwl3945 | ok | drivers/net/wireless/intel/iwlegacy | 249 | 220 | 29 | 0 | 0 | 88% |
| snd-sof-intel-hda-common | ok | sound/soc/sof/intel | 199 | 170 | 29 | 0 | 0 | 85% |
| snd-usb-line6 | ok | sound/usb/line6 | 198 | 169 | 29 | 0 | 0 | 85% |
| btmrvl_sdio | ok | drivers/bluetooth | 195 | 166 | 29 | 0 | 0 | 85% |
| wfx | ok | drivers/net/wireless/silabs/wfx | 237 | 207 | 30 | 0 | 0 | 87% |
| tg3 | ok | drivers/net/ethernet/broadcom | 306 | 275 | 31 | 0 | 0 | 89% |
| dwc3 | ok | drivers/usb/dwc3 | 236 | 205 | 31 | 0 | 0 | 86% |
| rsi_91x | ok | drivers/net/wireless/rsi | 207 | 176 | 31 | 0 | 0 | 85% |
| snd-usb-caiaq | ok | sound/usb/caiaq | 193 | 162 | 31 | 0 | 0 | 83% |
| ixgbe | ok | drivers/net/ethernet/intel/ixgbe | 341 | 309 | 32 | 0 | 0 | 90% |
| mvpp2 | ok | drivers/net/ethernet/marvell/mvpp2 | 291 | 259 | 32 | 0 | 0 | 89% |
| txgbe | ok | drivers/net/ethernet/wangxun/txgbe | 281 | 249 | 32 | 0 | 0 | 88% |
| mt76 | ok | drivers/net/wireless/mediatek/mt76 | 261 | 229 | 32 | 0 | 0 | 87% |
| mtu3 | ok | drivers/usb/mtu3 | 218 | 186 | 32 | 0 | 0 | 85% |
| qtnfmac | ok | drivers/net/wireless/quantenna/qtnfmac | 217 | 185 | 32 | 0 | 0 | 85% |
| snd-usb-6fire | ok | sound/usb/6fire | 197 | 165 | 32 | 0 | 0 | 83% |
| drm_shmem_helper | ok | drivers/gpu/drm | 186 | 154 | 32 | 0 | 0 | 82% |
| drm_vram_helper | ok | drivers/gpu/drm | 182 | 150 | 32 | 0 | 0 | 82% |
| ath6kl_core | ok | drivers/net/wireless/ath/ath6kl | 230 | 197 | 33 | 0 | 0 | 85% |
| virtio_mem | ok | drivers/virtio | 210 | 177 | 33 | 0 | 0 | 84% |
| mlx4_core | ok | drivers/net/ethernet/mellanox/mlx4 | 290 | 256 | 34 | 0 | 0 | 88% |
| cdc_ncm | ok | drivers/net/usb | 204 | 170 | 34 | 0 | 0 | 83% |
| usbcore | ok | drivers/usb/core | 366 | 331 | 35 | 0 | 0 | 90% |
| ionic | ok | drivers/net/ethernet/pensando/ionic | 336 | 301 | 35 | 0 | 0 | 89% |
| iwl4965 | ok | drivers/net/wireless/intel/iwlegacy | 261 | 226 | 35 | 0 | 0 | 86% |
| mt7921e | ok | drivers/net/wireless/mediatek/mt76/mt7921 | 589 | 553 | 36 | 0 | 0 | 93% |
| rtw89_core | ok | drivers/net/wireless/realtek/rtw89 | 385 | 349 | 36 | 0 | 0 | 90% |
| rtw88_pci | ok | drivers/net/wireless/realtek/rtw88 | 402 | 365 | 37 | 0 | 0 | 90% |
| pds_core | ok | drivers/net/ethernet/amd/pds_core | 253 | 216 | 37 | 0 | 0 | 85% |
| zd1211rw | ok | drivers/net/wireless/zydas/zd1211rw | 217 | 180 | 37 | 0 | 0 | 82% |
| rt61pci | ok | drivers/net/wireless/ralink/rt2x00 | 201 | 164 | 37 | 0 | 0 | 81% |
| snd-pcm-oss | ok | sound/core/oss | 199 | 162 | 37 | 0 | 0 | 81% |
| sfc | ok | drivers/net/ethernet/sfc | 342 | 304 | 38 | 0 | 0 | 88% |
| usb-storage | ok | drivers/usb/storage | 230 | 192 | 38 | 0 | 0 | 83% |
| rtl8xxxu | ok | drivers/net/wireless/realtek/rtl8xxxu | 214 | 176 | 38 | 0 | 0 | 82% |
| mvneta | ok | drivers/net/ethernet/marvell | 248 | 209 | 39 | 0 | 0 | 84% |
| mt7601u | ok | drivers/net/wireless/mediatek/mt7601u | 239 | 200 | 39 | 0 | 0 | 83% |
| rtw88_core | ok | drivers/net/wireless/realtek/rtw88 | 236 | 197 | 39 | 0 | 0 | 83% |
| meson-drm | ok | drivers/gpu/drm/meson | 203 | 164 | 39 | 0 | 0 | 80% |
| mt76x0e | ok | drivers/net/wireless/mediatek/mt76/mt76x0 | 429 | 389 | 40 | 0 | 0 | 90% |
| mt76x2e | ok | drivers/net/wireless/mediatek/mt76/mt76x2 | 428 | 388 | 40 | 0 | 0 | 90% |
| mt7603e | ok | drivers/net/wireless/mediatek/mt76/mt7603 | 425 | 385 | 40 | 0 | 0 | 90% |
| rtl8188ee | ok | drivers/net/wireless/realtek/rtlwifi/rtl8188ee | 374 | 334 | 40 | 0 | 0 | 89% |
| ath11k | ok | drivers/net/wireless/ath/ath11k | 563 | 522 | 41 | 0 | 0 | 92% |
| rtl8821ae | ok | drivers/net/wireless/realtek/rtlwifi/rtl8821ae | 378 | 337 | 41 | 0 | 0 | 89% |
| rtl8192ee | ok | drivers/net/wireless/realtek/rtlwifi/rtl8192ee | 374 | 333 | 41 | 0 | 0 | 89% |
| mt792x-lib | ok | drivers/net/wireless/mediatek/mt76 | 413 | 371 | 42 | 0 | 0 | 89% |
| ehci-hcd | ok | drivers/usb/host | 380 | 338 | 42 | 0 | 0 | 88% |
| fsl-enetc | ok | drivers/net/ethernet/freescale/enetc | 290 | 248 | 42 | 0 | 0 | 85% |
| rt73usb | ok | drivers/net/wireless/ralink/rt2x00 | 201 | 159 | 42 | 0 | 0 | 79% |
| mt7925e | ok | drivers/net/wireless/mediatek/mt76/mt7925 | 443 | 400 | 43 | 0 | 0 | 90% |
| mt7921-common | ok | drivers/net/wireless/mediatek/mt76/mt7921 | 426 | 383 | 43 | 0 | 0 | 89% |
| wil6210 | ok | drivers/net/wireless/ath/wil6210 | 310 | 267 | 43 | 0 | 0 | 86% |
| dwc2 | ok | drivers/usb/dwc2 | 229 | 186 | 43 | 0 | 0 | 81% |
| wl12xx | ok | drivers/net/wireless/ti/wl12xx | 203 | 160 | 43 | 0 | 0 | 78% |
| mt7615e | ok | drivers/net/wireless/mediatek/mt76/mt7615 | 442 | 398 | 44 | 0 | 0 | 90% |
| ath5k | ok | drivers/net/wireless/ath/ath5k | 223 | 179 | 44 | 0 | 0 | 80% |
| wl18xx | ok | drivers/net/wireless/ti/wl18xx | 220 | 176 | 44 | 0 | 0 | 80% |
| mxsfb | ok | drivers/gpu/drm/mxsfb | 218 | 174 | 44 | 0 | 0 | 79% |
| xhci-pci | ok | drivers/usb/host | 420 | 375 | 45 | 0 | 0 | 89% |
| usbserial | ok | drivers/usb/serial | 372 | 327 | 45 | 0 | 0 | 87% |
| i40e | ok | drivers/net/ethernet/intel/i40e | 353 | 308 | 45 | 0 | 0 | 87% |
| brcmfmac | ok | drivers/net/wireless/broadcom/brcm80211/brcmfmac | 264 | 219 | 45 | 0 | 0 | 82% |
| b43legacy | ok | drivers/net/wireless/broadcom/b43legacy | 252 | 207 | 45 | 0 | 0 | 82% |
| mt7915e | ok | drivers/net/wireless/mediatek/mt76/mt7915 | 447 | 401 | 46 | 0 | 0 | 89% |
| mt7996e | ok | drivers/net/wireless/mediatek/mt76/mt7996 | 447 | 401 | 46 | 0 | 0 | 89% |
| wlcore | ok | drivers/net/wireless/ti/wlcore | 283 | 237 | 46 | 0 | 0 | 83% |
| mt76-usb | ok | drivers/net/wireless/mediatek/mt76 | 414 | 367 | 47 | 0 | 0 | 88% |
| mwifiex | ok | drivers/net/wireless/marvell/mwifiex | 287 | 240 | 47 | 0 | 0 | 83% |
| ath11k_pci | ok | drivers/net/wireless/ath/ath11k | 222 | 175 | 47 | 0 | 0 | 78% |
| brcmsmac | ok | drivers/net/wireless/broadcom/brcm80211/brcmsmac | 246 | 198 | 48 | 0 | 0 | 80% |
| cdc-acm | ok | drivers/usb/class | 219 | 171 | 48 | 0 | 0 | 78% |
| cxgb4 | ok | drivers/net/ethernet/chelsio/cxgb4 | 360 | 311 | 49 | 0 | 0 | 86% |
| ttm | ok | drivers/gpu/drm/ttm | 251 | 202 | 49 | 0 | 0 | 80% |
| iwldvm | ok | drivers/net/wireless/intel/iwlwifi/dvm | 394 | 343 | 51 | 0 | 0 | 87% |
| fec | ok | drivers/net/ethernet/freescale | 320 | 269 | 51 | 0 | 0 | 84% |
| virtio_blk | ok | drivers/block | 307 | 256 | 51 | 0 | 0 | 83% |
| virtio_net | ok | drivers/net | 269 | 217 | 52 | 0 | 0 | 80% |
| rvu_nicpf | ok | drivers/net/ethernet/marvell/octeontx2/nic | 308 | 255 | 53 | 0 | 0 | 82% |
| bochs | ok | drivers/gpu/drm/tiny | 270 | 217 | 53 | 0 | 0 | 80% |
| snd-pcm | ok | sound/core | 270 | 217 | 53 | 0 | 0 | 80% |
| uas | ok | drivers/usb/storage | 250 | 197 | 53 | 0 | 0 | 78% |
| panfrost | ok | drivers/gpu/drm/panfrost | 260 | 206 | 54 | 0 | 0 | 79% |
| snd-sof-pci-intel-mtl | ok | sound/soc/sof/intel | 245 | 191 | 54 | 0 | 0 | 77% |
| mlxsw_core | ok | drivers/net/ethernet/mellanox/mlxsw | 238 | 184 | 54 | 0 | 0 | 77% |
| virtio_pci | ok | drivers/virtio | 236 | 182 | 54 | 0 | 0 | 77% |
| ath12k | ok | drivers/net/wireless/ath/ath12k | 598 | 543 | 55 | 0 | 0 | 90% |
| mac80211_hwsim | ok | drivers/net/wireless/virtual | 269 | 214 | 55 | 0 | 0 | 79% |
| carl9170 | ok | drivers/net/wireless/ath/carl9170 | 246 | 191 | 55 | 0 | 0 | 77% |
| cirrus | ok | drivers/gpu/drm/tiny | 214 | 157 | 57 | 0 | 0 | 73% |
| rtl8723be | ok | drivers/net/wireless/realtek/rtlwifi/rtl8723be | 393 | 334 | 59 | 0 | 0 | 84% |
| btusb | ok | drivers/bluetooth | 339 | 280 | 59 | 0 | 0 | 82% |
| rtl8723ae | ok | drivers/net/wireless/realtek/rtlwifi/rtl8723ae | 394 | 333 | 61 | 0 | 0 | 84% |
| lima | ok | drivers/gpu/drm/lima | 254 | 193 | 61 | 0 | 0 | 75% |
| snd-sof-pci-intel-tgl | ok | sound/soc/sof/intel | 254 | 191 | 63 | 0 | 0 | 75% |
| stmmac | ok | drivers/net/ethernet/stmicro/stmmac | 351 | 287 | 64 | 0 | 0 | 81% |
| rockchipdrm | ok | drivers/gpu/drm/rockchip | 227 | 162 | 65 | 0 | 0 | 71% |
| simpledrm | ok | drivers/gpu/drm/tiny | 223 | 158 | 65 | 0 | 0 | 70% |
| ath10k_core | ok | drivers/net/wireless/ath/ath10k | 303 | 237 | 66 | 0 | 0 | 78% |
| b43 | ok | drivers/net/wireless/broadcom/b43 | 264 | 198 | 66 | 0 | 0 | 75% |
| snd-sof-pci-intel-lnl | ok | sound/soc/sof/intel | 257 | 191 | 66 | 0 | 0 | 74% |
| mali-dp | ok | drivers/gpu/drm/arm | 240 | 174 | 66 | 0 | 0 | 72% |
| snd-hda-codec-hdmi | ok | sound/pci/hda | 228 | 162 | 66 | 0 | 0 | 71% |
| ath10k_pci | ok | drivers/net/wireless/ath/ath10k | 448 | 381 | 67 | 0 | 0 | 85% |
| hyperv_drm | ok | drivers/gpu/drm/hyperv | 290 | 223 | 67 | 0 | 0 | 76% |
| hibmc-drm | ok | drivers/gpu/drm/hisilicon/hibmc | 228 | 161 | 67 | 0 | 0 | 70% |
| snd-usb-audio | ok | sound/usb | 256 | 188 | 68 | 0 | 0 | 73% |
| imx-dcss | ok | drivers/gpu/drm/imx/dcss | 254 | 186 | 68 | 0 | 0 | 73% |
| mgag200 | ok | drivers/gpu/drm/mgag200 | 244 | 176 | 68 | 0 | 0 | 72% |
| bnxt_en | ok | drivers/net/ethernet/broadcom/bnxt | 402 | 333 | 69 | 0 | 0 | 82% |
| rtl8192ce | ok | drivers/net/wireless/realtek/rtlwifi/rtl8192ce | 404 | 333 | 71 | 0 | 0 | 82% |
| rtl8192cu | ok | drivers/net/wireless/realtek/rtlwifi/rtl8192cu | 397 | 326 | 71 | 0 | 0 | 82% |
| snd-sof | ok | sound/soc/sof | 325 | 254 | 71 | 0 | 0 | 78% |
| udl | ok | drivers/gpu/drm/udl | 230 | 159 | 71 | 0 | 0 | 69% |
| tidss | ok | drivers/gpu/drm/tidss | 256 | 184 | 72 | 0 | 0 | 71% |
| v3d | ok | drivers/gpu/drm/v3d | 261 | 186 | 75 | 0 | 0 | 71% |
| exynosdrm | ok | drivers/gpu/drm/exynos | 238 | 161 | 77 | 0 | 0 | 67% |
| fsl-dpaa2-eth | ok | drivers/net/ethernet/freescale/dpaa2 | 339 | 261 | 78 | 0 | 0 | 76% |
| rcar-du-drm | ok | drivers/gpu/drm/renesas/rcar-du | 258 | 180 | 78 | 0 | 0 | 69% |
| ast | ok | drivers/gpu/drm/ast | 251 | 173 | 78 | 0 | 0 | 68% |
| vkms | ok | drivers/gpu/drm/vkms | 246 | 167 | 79 | 0 | 0 | 67% |
| drm | ok | drivers/gpu/drm | 362 | 282 | 80 | 0 | 0 | 77% |
| rt2800pci | ok | drivers/net/wireless/ralink/rt2x00 | 234 | 154 | 80 | 0 | 0 | 65% |
| rt2800usb | ok | drivers/net/wireless/ralink/rt2x00 | 237 | 156 | 81 | 0 | 0 | 65% |
| mlx5_core | ok | drivers/net/ethernet/mellanox/mlx5/core | 388 | 305 | 83 | 0 | 0 | 78% |
| vboxvideo | ok | drivers/gpu/drm/vboxvideo | 246 | 161 | 85 | 0 | 0 | 65% |
| rtl8192de | ok | drivers/net/wireless/realtek/rtlwifi/rtl8192de | 420 | 333 | 87 | 0 | 0 | 79% |
| komeda | ok | drivers/gpu/drm/arm/display/komeda | 271 | 180 | 91 | 0 | 0 | 66% |
| iwlmvm | ok | drivers/net/wireless/intel/iwlwifi/mvm | 455 | 362 | 93 | 0 | 0 | 79% |
| snd-hda-codec | ok | sound/pci/hda | 293 | 199 | 94 | 0 | 0 | 67% |
| gud | ok | drivers/gpu/drm/gud | 265 | 171 | 94 | 0 | 0 | 64% |
| etnaviv | ok | drivers/gpu/drm/etnaviv | 329 | 234 | 95 | 0 | 0 | 71% |
| snd-hda-codec-generic | ok | sound/pci/hda | 297 | 202 | 95 | 0 | 0 | 68% |
| ath9k_htc | ok | drivers/net/wireless/ath/ath9k | 281 | 183 | 98 | 0 | 0 | 65% |
| mediatek-drm | ok | drivers/gpu/drm/mediatek | 276 | 178 | 98 | 0 | 0 | 64% |
| mlx4_en | ok | drivers/net/ethernet/mellanox/mlx4 | 349 | 250 | 99 | 0 | 0 | 71% |
| ice | ok | drivers/net/ethernet/intel/ice | 454 | 351 | 103 | 0 | 0 | 77% |
| snd-hda-intel | ok | sound/pci/hda | 341 | 237 | 104 | 0 | 0 | 69% |
| panthor | ok | drivers/gpu/drm/panthor | 331 | 227 | 104 | 0 | 0 | 68% |
| gma500_gfx | ok | drivers/gpu/drm/gma500 | 312 | 208 | 104 | 0 | 0 | 66% |
| uvcvideo | ok | drivers/media/usb/uvc | 312 | 203 | 109 | 0 | 0 | 65% |
| qxl | ok | drivers/gpu/drm/qxl | 291 | 180 | 111 | 0 | 0 | 61% |
| loongson | ok | drivers/gpu/drm/loongson | 299 | 186 | 113 | 0 | 0 | 62% |
| snd-hda-codec-realtek | ok | sound/pci/hda | 319 | 205 | 114 | 0 | 0 | 64% |
| ath9k | ok | drivers/net/wireless/ath/ath9k | 334 | 199 | 135 | 0 | 0 | 59% |
| drm_kms_helper | ok | drivers/gpu/drm | 323 | 184 | 139 | 0 | 0 | 56% |
| virtio-gpu | ok | drivers/gpu/drm/virtio | 334 | 178 | 156 | 0 | 0 | 53% |
| msm | ok | drivers/gpu/drm/msm | 444 | 279 | 165 | 0 | 0 | 62% |
| vc4 | ok | drivers/gpu/drm/vc4 | 392 | 218 | 174 | 0 | 0 | 55% |
| vmwgfx | ok | drivers/gpu/drm/vmwgfx | 459 | 259 | 200 | 0 | 0 | 56% |
| tegra-drm | ok | drivers/gpu/drm/tegra | 447 | 224 | 223 | 0 | 0 | 50% |
| radeon | ok | drivers/gpu/drm/radeon | 510 | 284 | 226 | 0 | 0 | 55% |
| xe | ok | drivers/gpu/drm/xe | 565 | 332 | 233 | 0 | 0 | 58% |
| amdgpu | ok | drivers/gpu/drm/amd/amdgpu | 860 | 415 | 445 | 0 | 0 | 48% |
| i915 | ok | drivers/gpu/drm/i915 | 1071 | 622 | 449 | 0 | 0 | 58% |

## Not building yet

| driver | build | reason |
|---|---|---|
| nouveau | FAIL(source) | missing source: drivers/gpu/drm/nouveau/nvkm/subdev/i2c/aux.c |

## Re-running

```sh
kld/tools/census_all.sh                 # the whole list, ~< 1 h at -j6
kld/tools/census_all.sh e1000e r8169    # a few drivers
RESUME=1 kld/tools/census_all.sh        # continue an interrupted run
```

Driver list: `kld/config/census_drivers.txt`. A name needs no Makefile entry: the source list is resolved from the kernel's own Kbuild Makefiles (`kld/tools/kbuild_resolve.py`) against the pinned config, honouring `Kbuild`, `include` and simple variables the way the in-tree build does.

Preflight the list before a long run (it reports a name that does not resolve, a source the tree lacks, and a name two build files declare, which the resolver would otherwise merge):

```sh
python3 kld/tools/kbuild_resolve.py --linux <tree> \
  --autoconf kld/build/kgen/include/generated/autoconf.h \
  --audit kld/config/census_drivers.txt
```

