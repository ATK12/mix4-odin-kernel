### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers
### Xiaomi MIX 4 (odin) — Project Odin 5.4.233 #151 — Packaged by atk12

### AnyKernel setup
properties() { '
kernel.string=Mi MIX4 (odin) Project Odin 5.4.233 #151 + Unified Module by atk12
do.devicecheck=1
device.name1=odin
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
supported.versions=
supported.patchlevels=
'; }

### AnyKernel install
boot_attributes() {
set_perm_recursive 0 0 755 644 $RAMDISK/*;
set_perm_recursive 0 0 750 750 $RAMDISK/init* $RAMDISK/sbin;
}

BLOCK=/dev/block/bootdevice/by-name/boot;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

ui_print " ";
ui_print "***********************************************";
ui_print "  Mi MIX4 (odin) - Project Odin 5.4.233 #151";
ui_print "  Base: MIUI 14 V14.0.8.0.TKMCNXM (Android 13)";
ui_print "  ODIN_CTRL supercall + Unified Module";
ui_print "  Packaged by atk12";
ui_print "***********************************************";
ui_print " ";

. tools/ak3-core.sh;
dump_boot;
write_boot;

### Bundled Odin Unified Module (zero-mount single module)
MODZIP="$AKHOME/module/odin_unified_module.zip";
if [ -f "$MODZIP" ]; then
  ui_print " ";
  ui_print "- Installing Odin Unified Module...";
  if [ -x /data/adb/ksu/bin/ksud ]; then
    /data/adb/ksu/bin/ksud module install "$MODZIP" && \
      ui_print "- Odin Unified Module installed via KernelSU" || \
      ui_print "! ksud module install failed; please install odin_unified_module.zip manually";
  elif [ -x /data/adb/magisk/magisk ]; then
    /data/adb/magisk/magisk --install-module "$MODZIP" && \
      ui_print "- Odin Unified Module installed via Magisk" || \
      ui_print "! magisk module install failed; please install odin_unified_module.zip manually";
  elif command -v magisk >/dev/null 2>&1; then
    magisk --install-module "$MODZIP" && \
      ui_print "- Odin Unified Module installed via Magisk" || \
      ui_print "! magisk module install failed; please install odin_unified_module.zip manually";
  elif [ -d /data/adb/modules ]; then
    MODDST=/data/adb/modules/odin_unified;
    rm -rf "$MODDST";
    mkdir -p "$MODDST" /data/adb/odin_ctrl;
    chmod 0700 /data/adb/odin_ctrl;
    chown 0:0 /data/adb/odin_ctrl;
    "$BIN/busybox" unzip -oq "$MODZIP" -d "$MODDST";
    chmod 0755 "$MODDST/bin/odin_cli" "$MODDST/bin/odin_leica_postproc" \
      "$MODDST/bin/odin_leica_batch.sh" "$MODDST/bin/odin_bench_apex.sh" \
      "$MODDST/post-fs-data.sh" "$MODDST/service.sh" "$MODDST/customize.sh" 2>/dev/null;
    chown -R 0:0 "$MODDST" 2>/dev/null;
    chcon -R u:object_r:system_file:s0 "$MODDST" 2>/dev/null;
    for old in odin_ctrl odin_17u_bridge odin_leica; do
      [ -d "/data/adb/modules/$old" ] && touch "/data/adb/modules/$old/remove" 2>/dev/null;
    done;
    ui_print "- Odin Unified Module extracted to $MODDST";
  else
    ui_print "! /data/adb not mounted (encrypted recovery); kernel OK.";
    ui_print "! Please install odin_unified_module.zip after boot.";
  fi;
fi;

ui_print " ";
ui_print "All done. by atk12";
ui_print " ";
