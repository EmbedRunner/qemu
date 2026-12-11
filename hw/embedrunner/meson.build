# EmbedRunner bridge module (GPL-2.0-or-later). See qemu/README.md in the EmbedRunner repo.
fs = import('fs')

# build.sh copies the Rust staticlib (crates/emrun-bridge-ffi) into lib/.
# Without it, a stub link layer is compiled so the machine can still run standalone.
dgl_lib = meson.current_source_dir() / 'lib' / 'libemrun_bridge_ffi.a'
if fs.exists(dgl_lib)
  dgl_link_args = [dgl_lib]
  # Native libs the Rust staticlib needs (rustc --print native-static-libs);
  # see crates/emrun-bridge-ffi/README.md.
  if host_os == 'darwin'
    dgl_link_args += ['-liconv', '-lm']
  elif host_os == 'windows'
    dgl_link_args += ['-lntdll', '-luserenv', '-lws2_32']
  else
    dgl_link_args += ['-lpthread', '-ldl', '-lm', '-lrt']
  endif
  dgl_link = declare_dependency(include_directories: include_directories('lib'),
                                link_args: dgl_link_args)
  dgl_link_src = []
else
  dgl_link = declare_dependency(include_directories: include_directories('.'))
  dgl_link_src = files('dgl-link-stub.c')
endif

arm_common_ss.add(when: 'CONFIG_DGL_NODE',
                  if_true: [files('dgl-node.c', 'dgl-node-build.c', 'dgl-node-run.c',
                                  'dgl-ethernet-prototype.c', 'dgl-node-a.c',
                                  'dgl-uart.c', 'dgl-snapshot.c', 'dgl-debug.c'),
                            dgl_link_src, dgl_link])

# Shared guest RAM backend (memory-backend-dgl-shm, D-40). Target-independent;
# rt provides shm_open on older glibc.
system_ss.add(when: 'CONFIG_DGL_NODE', if_true: [files('dgl-shm-backend.c'), rt])

# Standalone i.MX6 SATA verification uses the opt-in SABRE Lite fixture.
arm_common_ss.add(when: 'CONFIG_AHCI_SYSBUS', if_true: files('dgl-imx6-sata.c'))

# Isolated aggregate/bridge compatibility proof; no public node description.
arm_common_ss.add(when: ['CONFIG_DGL_NODE', 'CONFIG_FSL_IMX6'],
                  if_true: files('dgl-imx6-link-test.c'))

dgl_imx6_ss = ss.source_set()
dgl_imx6_ss.add(when: 'CONFIG_FSL_IMX6',
                if_true: files('dgl-node-imx6.c', 'dgl-diagnostic-mmio.c',
                               'dgl-imx6-gpc-probe.c', 'dgl-imx6-mmdc-probe.c',
                               'dgl-imx6-iomuxc-gpr.c', 'dgl-imx6-pinctrl.c',
                               'dgl-imx6-apbh.c', 'dgl-imx6-ipu-probe.c',
                               'dgl-imx6-caam-probe.c', 'dgl-imx6-ocotp-probe.c',
                               'dgl-imx6-ssi-probe.c', 'dgl-imx6-audmux.c',
                               'dgl-imx6-usbmisc-probe.c', 'dgl-imx6-weim.c',
                               'dgl-imx6-sdma-probe.c', 'dgl-i2c-bridge.c',
                               'dgl-isolated-peer.c', 'dgl-imx6-gpio-board.c'),
                if_false: files('dgl-node-imx6-stub.c'))
arm_common_ss.add_all(when: 'CONFIG_DGL_NODE', if_true: dgl_imx6_ss)

# Public binary Linux verification uses a separate SABRE Lite derivative.
arm_common_ss.add(when: ['CONFIG_DGL_NODE', 'CONFIG_SABRELITE'],
                  if_true: files('dgl-imx6-apbh-fixture.c', 'dgl-imx6-gpio-fixture.c'))
