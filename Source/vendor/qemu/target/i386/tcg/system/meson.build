i386_system_ss.add(when: ['CONFIG_TCG', 'CONFIG_SYSTEM_ONLY'], if_true: files(
  'tcg-cpu.c',
  'smm_helper.c',
  'excp_helper.c',
  'bpt_helper.c',
  'misc_helper.c',
  'fpu_helper.c',
  'svm_helper.c',
  'seg_helper.c',
  'vim-video-hc.c',
))
if host_os == 'darwin'
  i386_system_ss.add(when: ['CONFIG_TCG', 'CONFIG_SYSTEM_ONLY'],
                     if_true: declare_dependency(link_args: [
                       '-framework', 'VideoToolbox',
                       '-framework', 'CoreMedia',
                       '-framework', 'CoreVideo',
                       '-framework', 'IOSurface',
                       '-framework', 'CoreFoundation',
                     ]))
endif
if hvdbt.found()
  i386_system_ss.add(files('hvdbt.c'), hvdbt)
endif
