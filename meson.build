project('mistserver', 'cpp', meson_version: '>=1.6.0', default_options: ['cpp_std=c++11'])
add_project_arguments(['-funsigned-char', '-D_LARGEFILE_SOURCE','-Wno-sign-compare', '-Wparentheses', '-Wno-non-virtual-dtor', '-Wno-strict-aliasing'], language: 'cpp')
fs = import('fs')

if host_machine.system() == 'darwin'
  add_project_arguments(['-D__APPLE_USE_RFC_3542'], language: 'cpp')
endif


if host_machine.system() == 'cygwin'
  add_project_arguments(['-DWIN32_LEAN_AND_MEAN'], language: 'cpp')
endif

# Ensures the "mist" directory is in the include path
incroot = include_directories('.')

# Sets the RELEASE, if not set externally
release = get_option('RELEASE')
if release.contains('DEFAULT')
    release = 'Generic_'+target_machine.cpu_family()
endif
release = release.strip()

# Grab version number from git, if available; --tags also counts tags without a message
# Falls back to a file called "VERSION" or the string "Unknown" otherwise
git = find_program('git', required: false)
if git.found()
  rv = run_command(git, 'describe', '--tags', check: false)
  version = rv.stdout().strip()
  if rv.returncode() != 0
    if fs.is_file('VERSION')
      version = fs.read('VERSION').strip()
    else 
      version = get_option('VERSION')
    endif
  endif
else
  if fs.is_file('VERSION')
    version = fs.read('VERSION').strip()
  else 
    version = get_option('VERSION')
  endif
endif

# Handle all options
string_opt = '-D@0@="@1@"'
int_opt = '-D@0@=@1@'

option_defines = [
    string_opt.format('APPNAME', get_option('APPNAME')),
    int_opt.format('DEBUG', get_option('DEBUG')),
    string_opt.format('RELEASE' ,release),
    string_opt.format('PACKAGE_VERSION' ,version),
    int_opt.format('SHM_DATASIZE', get_option('DATASIZE')),
    int_opt.format('STAT_CUTOFF', get_option('STAT_CUTOFF')),
    int_opt.format('STATS_DELAY', get_option('STATS_DELAY')),
    string_opt.format('UDP_API_HOST' ,get_option('UDP_API_HOST')),
    int_opt.format('UDP_API_PORT', get_option('UDP_API_PORT')),
]

if not get_option('NOSHM') and host_machine.system() != 'darwin'
  option_defines += '-DSHM_ENABLED=1'
endif

usessl = true
if get_option('NOSSL')
  usessl = false
else
  option_defines += '-DSSL=1'
endif

if not get_option('NOQUIRC')
  option_defines += '-DHASQUIRC=1'
endif

if not get_option('NOUPDATE')
  option_defines += '-DUPDATER=1'
endif

if get_option('NOAUTH')
  option_defines += '-DNOAUTH=1'
endif

if not get_option('DISKSERIAL').contains('DEFAULT')
  option_defines += string_opt.format('DISKSERIAL',get_option('DISKSERIAL'))
endif

if not get_option('FILLER_DATA').contains('DEFAULT')
  option_defines += string_opt.format('FILLER_DATA',get_option('FILLER_DATA'))
endif

if not get_option('SHARED_SECRET').contains('DEFAULT')
  option_defines += string_opt.format('SHARED_SECRET',get_option('SHARED_SECRET'))
endif

if get_option('WITH_THREADNAMES')
  option_defines += '-DWITH_THREADNAMES=1'
endif

if get_option('NOLLHLS')
  option_defines += '-DNOLLHLS=1'
endif

if get_option('DOCKERRUN')
  option_defines += '-DDOCKERRUN'
endif

# End of options

message('Building release @0@ for version @1@ @ debug level @2@'.format(release, version, get_option('DEBUG')))

# Set dependencies

mist_deps = []
ccpp = meson.get_compiler('cpp')

# libxml2 needed for ONVIF camera discovery (xml.cpp, soap.cpp, device_onvif.cpp)
libxml2 = dependency('libxml-2.0', required: false)
have_libxml2 = libxml2.found()

if ccpp.has_header_symbol('netinet/in.h', 'IPV6_RECVPKTINFO', args:['-D__APPLE_USE_RFC_3542']) and ccpp.has_header_symbol('netinet/in.h', 'IP_PKTINFO', args:['-D__APPLE_USE_RFC_3542'])
  option_defines += '-DHASPKTINFO'
endif

if host_machine.system() == 'cygwin'
  if ccpp.has_header_symbol('netinet/in.h', 'IPV6_PKTINFO', args:['-DWIN32_LEAN_AND_MEAN']) and ccpp.has_header_symbol('netinet/in.h', 'IP_PKTINFO', args:['-DWIN32_LEAN_AND_MEAN'])
    option_defines += '-DHASPKTINFO'
  endif
endif

if ccpp.has_header('execinfo.h')
  option_defines += '-DHASEXECINFO'
endif

if ccpp.has_header('sys/wait.h')
  option_defines += '-DHASSYSWAIT'
endif

if usessl
  mbedtls = dependency('mbedtls', required: false, fallback: ['mbedtls', 'mbedtls_dep'])
  if mbedtls.type_name() == 'internal'
    mbedtls_proj = subproject('mbedtls')
    mbedtls = mbedtls_proj.get_variable('mbedtls_dep')
    mbedx509 = mbedtls_proj.get_variable('mbedx509_dep')
    mbedcrypto = mbedtls_proj.get_variable('mbedcrypto_dep')
  else
    mbedx509 = ccpp.find_library('mbedx509', required: false)
    mbedcrypto = ccpp.find_library('mbedcrypto', required: false)
  endif

  ##This currently only works for MbedTLS < 3
  code_upstream = '''
  #include <mbedtls/ssl.h>
  static mbedtls_ssl_srtp_profile srtp_profiles[] ={MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80, MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32, MBEDTLS_TLS_SRTP_UNSET};
  static int test(){
    mbedtls_ssl_config ssl_conf;
    mbedtls_ssl_conf_dtls_srtp_protection_profiles(&ssl_conf, srtp_profiles);
    return 0;
  }
  '''

  # Test if we can compile the way we expect
  code_ddvtech = '''
  #include <mbedtls/ssl.h>
  mbedtls_ssl_srtp_profile srtp_profiles[]={MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_80, MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_32};
  static int test(){
    mbedtls_ssl_config ssl_conf;
    mbedtls_ssl_conf_dtls_srtp_protection_profiles(&ssl_conf, srtp_profiles, sizeof(srtp_profiles) / sizeof(srtp_profiles[0]));
    return 0;
  }
  '''

  if mbedtls.type_name() == 'internal'
    have_upstream_mbedtls_srtp = true
  else
    have_upstream_mbedtls_srtp = ccpp.compiles(code_upstream, dependencies: [mbedtls, mbedx509, mbedcrypto], name: 'MbedTLS SRTP is upstream')
    if not have_upstream_mbedtls_srtp
      ddvtech_mbedtls = ccpp.compiles(code_ddvtech, dependencies: [mbedtls, mbedx509, mbedcrypto], name: 'MbedTLS is DDVTech fork')
      if not mbedtls.found() or not ddvtech_mbedtls
        have_upstream_mbedtls_srtp = true
        mbedtls_proj = subproject('mbedtls')
        mbedtls = mbedtls_proj.get_variable('mbedtls_dep')
        mbedx509 = mbedtls_proj.get_variable('mbedx509_dep')
        mbedcrypto = mbedtls_proj.get_variable('mbedcrypto_dep')
        # Make nested fallbacks such as libsrtp2 consume the same bundled MbedTLS.
        # Otherwise they may rediscover the system MbedTLS and put both versions
        # on every executable's link line, causing duplicate symbols.
        meson.override_dependency('mbedtls', mbedtls)
      endif
    endif
  endif
  option_defines += int_opt.format('HAVE_UPSTREAM_MBEDTLS_SRTP', have_upstream_mbedtls_srtp.to_int())
  mist_deps += [mbedtls, mbedx509, mbedcrypto]
  mist_deps += dependency('libsrtp2', default_options: ['tests=disabled', 'crypto-library=mbedtls'], fallback: ['libsrtp2', 'libsrtp2_dep'])

  usrsctp_dep = false
  if not get_option('NOUSRSCTP') and host_machine.system() != 'cygwin'
    usrsctp_dep = dependency('usrsctp', fallback: ['usrsctp', 'usrsctp_dep'])
    # usrsctp's own CMake install writes includedir=<prefix>/include/usrsctp into usrsctp.pc but installs usrsctp.h
    # directly under <prefix>/include (as Homebrew's build does), so its cflags do not find the header.
    if usrsctp_dep.found() and usrsctp_dep.type_name() == 'pkgconfig' and not ccpp.has_header('usrsctp.h', dependencies: usrsctp_dep)
      usrsctp_include = usrsctp_dep.get_variable(pkgconfig: 'prefix') / 'include'
      usrsctp_fixed = declare_dependency(dependencies: usrsctp_dep, compile_args: ['-I' + usrsctp_include])
      if ccpp.has_header('usrsctp.h', dependencies: usrsctp_fixed)
        usrsctp_dep = usrsctp_fixed
      else
        usrsctp_dep = subproject('usrsctp').get_variable('usrsctp_dep')
      endif
    endif
  endif
  have_usrsctp = not get_option('NOUSRSCTP') and host_machine.system() != 'cygwin' and usrsctp_dep.found()
  if have_usrsctp
    option_defines += '-DWITH_DATACHANNELS'
  endif
endif

libsrt = false
libsrt_has_shutdown = false
if not get_option('NOSRT')
  # macOS refuses a sendmsg() that names a destination on a connected UDP socket (EISCONN), and libsrt names one on
  # every send. MistOutTSSRT hands each accepted peer a connected socket, so on macOS only the fallback with
  # libsrt_macos.diff can answer a handshake; a system libsrt there never accepts a caller.
  if host_machine.system() != 'darwin'
    libsrt = dependency('srt', required: false)
  else
    libsrt = dependency('', required: false)
  endif
  if libsrt.found()
    # Compiler feature checks only accept external dependencies. Keep this check
    # on the system dependency before the fallback can replace it with Meson's
    # internal DependencyHolder.
    libsrt_has_shutdown = ccpp.has_header_symbol(
      'srt/srt.h', 'SRTS_SHUTDOWN', dependencies: libsrt)
  else
    libsrt_proj = subproject('libsrt', default_options: ['default_library=static'])
    libsrt = libsrt_proj.get_variable('srt_dep')
    # The pinned 1.5.6 fallback declares SRTS_SHUTDOWN and implements the state
    # in srtcore/api.cpp; its compile is the feature check.
    libsrt_has_shutdown = true
  endif
endif
have_srt = not get_option('NOSRT') and libsrt.found()
if have_srt
  option_defines += '-DWITH_SRT'
  if libsrt_has_shutdown
    option_defines += '-DHAVE_SRTS_SHUTDOWN'
  endif
endif

librist = false
if not get_option('NORIST')
  librist = dependency('librist', fallback: ['librist', 'librist_dep'], default_options:['test=false', 'built_tools=false'])
endif
have_librist = not get_option('NORIST') and librist.found()

av_libs = []
if get_option('WITH_AV')
  # Keep the fallback build intentional and reproducible: this is the codec/filter
  # contract for all WITH_AV targets, including MistProcAV, MistInAV, MistProcThumbs,
  # and MistOutJPEGReceiver. System FFmpeg dependencies ignore these options; they
  # only apply when Meson enters the pinned FFmpeg subproject.
  ffmpeg_opts = [
    'prefer_static=true',
    'auto_features=disabled',
    'gpl=enabled',
    'version3=enabled',
    'protocols=enabled',
    'demuxers=enabled',
    'muxers=enabled',
    'bsfs=enabled',
    'parsers=enabled',
    'filters=enabled',
    'libmp3lame=enabled',
    'libmp3lame_encoder=enabled',
    'libopus=enabled',
    'libopus_decoder=enabled',
    'libopus_encoder=enabled',
    'libvpx=enabled',
    'libvpx_vp8_decoder=enabled',
    'libvpx_vp8_encoder=enabled',
    'libvpx_vp9_decoder=enabled',
    'libvpx_vp9_encoder=enabled',
    'libx264=enabled',
    'libx264_encoder=enabled',
    'libx265=enabled',
    'libx265_encoder=enabled',
    'libdav1d=enabled',
    'libdav1d_decoder=enabled',
    'libaom=enabled',
    'libaom_av1_decoder=enabled',
    'libaom_av1_encoder=enabled',
    'libsvtav1=enabled',
    'libsvtav1_encoder=enabled',
    'h264_parser=enabled',
    'h264_muxer=enabled',
    'h264_demuxer=enabled',
    'h264_decoder=enabled',
    'hevc_parser=enabled',
    'hevc_demuxer=enabled',
    'hevc_decoder=enabled',
    'av1_decoder=enabled',
    'av1_demuxer=enabled',
    'av1_parser=enabled',
    'vp8_decoder=enabled',
    'vp9_decoder=enabled',
    'vp9_parser=enabled',
    'mjpeg_decoder=enabled',
    'mjpeg_encoder=enabled',
    'mjpeg_demuxer=enabled',
    'mjpeg_muxer=enabled',
    'aac_decoder=enabled',
    'aac_encoder=enabled',
    'aac_parser=enabled',
    'opus_decoder=enabled',
    'opus_encoder=enabled',
    'opus_parser=enabled',
    'mp3_decoder=enabled',
    'mp3float_decoder=enabled',
    'mp2_decoder=enabled',
    'mpeg4_decoder=enabled',
    'mpeg1video_decoder=enabled',
    'mpeg2video_decoder=enabled',
    'ac3_decoder=enabled',
    'eac3_decoder=enabled',
    'theora_decoder=enabled',
    'flac_decoder=enabled',
    'flac_encoder=enabled',
    'vorbis_decoder=enabled',
    'vorbis_encoder=enabled',
    'pcm_s16be_decoder=enabled',
    'pcm_s16be_encoder=enabled',
    'pcm_s32be_decoder=enabled',
    'pcm_s32be_encoder=enabled',
    'rawvideo_decoder=enabled',
    'rawvideo_encoder=enabled',
    'vsrc_buffer_filter=enabled',
    'vsink_buffer_filter=enabled',
    'transpose_filter=enabled',
    'hflip_filter=enabled',
    'vflip_filter=enabled',
    'hwdownload_filter=enabled',
    'scale_filter=enabled',
    'format_filter=enabled',
    'aresample_filter=enabled',
    'decklink=disabled',
    'decklink_indev=disabled',
    'decklink_outdev=disabled',
  ]
  if host_machine.system() == 'linux'
    ffmpeg_opts += ['ffnvcodec=enabled', 'cuda=enabled', 'cuvid=enabled', 'nvdec=enabled', 'nvenc=enabled',
                    'ff_cuda_llvm=enabled', 'vaapi=enabled', 'vaapi_drm=enabled', 'libdrm=enabled',
                    'hwupload_filter=enabled', 'hwupload_cuda_filter=enabled', 'scale_cuda_filter=enabled',
                    'scale_vaapi_filter=enabled', 'transpose_vaapi_filter=enabled']
    foreach codec : ['h264', 'hevc', 'av1']
      ffmpeg_opts += [codec + '_nvenc_encoder=enabled']
    endforeach
    foreach codec : ['h264', 'hevc', 'av1', 'mjpeg', 'mpeg1', 'mpeg2', 'mpeg4', 'vc1', 'vp8', 'vp9']
      ffmpeg_opts += [codec + '_cuvid_decoder=enabled']
    endforeach
    foreach codec : ['h264', 'hevc', 'av1', 'mjpeg', 'mpeg1', 'mpeg2', 'mpeg4', 'vc1', 'vp8', 'vp9', 'wmv3']
      ffmpeg_opts += [codec + '_nvdec_hwaccel=enabled']
    endforeach
    foreach codec : ['h264', 'hevc', 'av1', 'h263', 'mjpeg', 'mpeg2', 'mpeg4', 'vc1', 'vp8', 'vp9', 'wmv3']
      ffmpeg_opts += [codec + '_vaapi_hwaccel=enabled']
    endforeach
    foreach codec : ['h264', 'hevc', 'av1', 'mjpeg', 'mpeg2', 'vp8', 'vp9']
      ffmpeg_opts += [codec + '_vaapi_encoder=enabled']
    endforeach
    # The Linux oneVPL runtime is supplied for Intel's x86 target architecture.
    if host_machine.cpu_family() == 'x86_64' or dependency('vpl', required: false).found()
      ffmpeg_opts += ['libvpl=enabled', 'vpp_qsv_filter=enabled', 'scale_qsv_filter=enabled']
      foreach codec : ['h264', 'hevc', 'av1', 'mjpeg', 'mpeg2', 'vc1', 'vp8', 'vp9']
        ffmpeg_opts += [codec + '_qsv_decoder=enabled']
      endforeach
      foreach codec : ['h264', 'hevc', 'av1', 'mjpeg', 'mpeg2', 'vp9']
        ffmpeg_opts += [codec + '_qsv_encoder=enabled']
      endforeach
    endif
  elif host_machine.system() == 'darwin'
    ffmpeg_opts += ['videotoolbox=enabled', 'scale_vt_filter=enabled', 'transpose_vt_filter=enabled']
    foreach codec : ['h263', 'h264', 'hevc', 'mpeg1', 'mpeg2', 'mpeg4', 'prores', 'vp9']
      ffmpeg_opts += [codec + '_videotoolbox_hwaccel=enabled']
    endforeach
    foreach codec : ['h264', 'hevc', 'prores']
      ffmpeg_opts += [codec + '_videotoolbox_encoder=enabled']
    endforeach
  endif
  av_libs += dependency('libswscale', fallback: ['ffmpeg', 'libswscale_dep'], default_options: ffmpeg_opts)
  av_libs += dependency('libavformat', fallback: ['ffmpeg', 'libavformat_dep'], default_options: ffmpeg_opts)
  av_libs += dependency('libavcodec', fallback: ['ffmpeg', 'libavcodec_dep'], default_options: ffmpeg_opts)
  av_libs += dependency('libavutil', fallback: ['ffmpeg', 'libavutil_dep'], default_options: ffmpeg_opts)
  av_libs += dependency('libswresample', fallback: ['ffmpeg', 'libswresample_dep'], default_options: ffmpeg_opts)
  av_libs += dependency('libavfilter', fallback: ['ffmpeg', 'libavfilter_dep'], default_options: ffmpeg_opts)
endif

onnx_libs = []
onnx_defines = []
onnx_rpath = ''
onnx_opt = get_option('ONNX')
onnx_profile = get_option('ONNX_PROFILE')
onnx_required = onnx_opt.enabled()

# ONNX Runtime and OpenCV are always linked shared: release packages ship the locked
# runtime libraries next to Mist with an executable-relative rpath. static: false keeps
# --prefer-static release builds from searching for archives that do not exist.
onnxruntime_dep = dependency('libonnxruntime', 'onnxruntime', required: onnx_required, static: false)
onnxruntime_usable = onnxruntime_dep.found()
# OpenCV 5 renamed its pkg-config file while retaining the component libraries. Probe
# both names and request exactly the modules used by libmistonnx. In particular,
# videoio was never used; imgcodecs, video and geometry are.
opencv_modules = ['core', 'imgproc', 'imgcodecs', 'video', 'geometry']
opencv_dep = dependency('opencv4', modules: opencv_modules, required: false, static: false)
if not opencv_dep.found()
  opencv_dep = dependency('opencv5', modules: opencv_modules, required: onnx_required, static: false)
endif

have_onnx = not onnx_opt.disabled() and onnxruntime_usable and opencv_dep.found()
if have_onnx
  onnx_libs += [onnxruntime_dep, opencv_dep]
  # LD_LIBRARY_PATH outranks DT_RUNPATH, so a host exporting another ONNX Runtime, OpenCV or
  # OpenVINO (OpenVINO's setupvars.sh does) would replace the locked prefix. Installed
  # targets linking it record the prefix as DT_RPATH, which the loader searches first.
  if host_machine.system() != 'darwin'
    onnx_rpath = onnxruntime_dep.get_variable(pkgconfig: 'libdir', default_value: '')
    onnx_libs += declare_dependency(link_args: '-Wl,--disable-new-dtags')
  endif
  onnx_defines += '-DMIST_ONNX_PROFILE="@0@"'.format(onnx_profile)
  message('ONNX support enabled (profile=@0@)'.format(onnx_profile))
else
  missing = []
  if not onnxruntime_usable
    missing += 'onnxruntime'
  endif
  if not opencv_dep.found()
    missing += 'opencv4'
  endif
  if onnx_opt.disabled()
    message('ONNX support disabled by -DONNX=disabled')
  else
    message('ONNX support disabled (missing: @0@)'.format(', '.join(missing)))
  endif
endif

# Add thread dependency since we always have thread code in libmist
mist_deps += dependency('threads')

# Add rt dependency when using shared memory
if not get_option('NOSHM') and host_machine.system() != 'darwin'
  mist_deps += ccpp.find_library('rt', required : true)
endif

#
if host_machine.system() == 'cygwin'
  option_defines += ['-D_POSIX_C_SOURCE=200112L', '-D_GNU_SOURCE', '-D_TTHREAD_POSIX_', '-D_TTHREAD_PLATFORM_DEFINED_']
  option_defines += '-D_GNU_SOURCE'
endif

# Add defines for size_t for platforms where is not equivalent to uint32_t or uint64_t
code_sizet_needed = '''
  #include <stdint.h>
  #include <sys/types.h>
  class A {
  public:
    A(){}
    A(const char*){}
    A(int32_t){}
    A(int64_t){}
    A(uint32_t){}
    A(uint64_t){}
    A(size_t){}
    A(double){}
  };
  A tmp;
'''
if ccpp.compiles(code_sizet_needed, name: 'Check if JSON class needs size_t variants')
  option_defines += '-DSIZET_VARIANT'
endif

# NDI support via runtime dynamic loading.
# For our targets (Linux/macOS server) the NDI SDK ships no static library - only the dynamic
# libndi.so.6 / libndi.dylib (static archives exist only for iOS/tvOS) - and load-time linking
# would add a hard libndi dependency (breaking our static release binaries), so we vendor the
# MIT-licensed SDK headers under lib/ndi/include and dlopen the runtime through the SDK loader
# table (see lib/device_ndi.cpp). Support is compiled in unless -DNONDI is set; it degrades to a
# no-op when the NDI runtime is not installed on the host. Only libdl is needed to link.
have_ndi = not get_option('NONDI')
ndi_deps = []
if have_ndi
  # dlopen/dlsym live in libc on glibc >= 2.34 and in libSystem on macOS; only add an
  # explicit -ldl on older systems. Avoiding a needless -ldl keeps libdl.so out of the
  # static release binaries' NEEDED list (the release verifier only allows libc/libm/etc.).
  if not ccpp.has_function('dlopen')
    ndi_libdl = ccpp.find_library('dl', required: false)
    if ndi_libdl.found()
      ndi_deps += ndi_libdl
    endif
  endif
endif
ndi_sdk_dep = declare_dependency(
  include_directories: include_directories('lib/ndi/include'),
  dependencies: ndi_deps,
)
if have_ndi
  option_defines += '-DWITH_NDI'
endif
if have_libxml2
  option_defines += '-DWITH_ONVIF'
endif

add_project_arguments(option_defines, language: 'cpp')

# V4L2 detection (used in src/input/meson.build and feature summary)
have_v4l2 = ccpp.has_header('linux/videodev2.h')


# Set build targets

executables = []

# Web sources
subdir('lsp')
subdir('generated')

# libmist
subdir('lib')
subdir('mist')

# Binaries
subdir('src')

exec_tgts = {}

## This makes sure all (installable) executables are build in top level directory
## Done because MistController expects its binaries to all be in the same directory
foreach exec : executables
  exec_override_options = []
  if exec.has_key('override_options')
    exec_override_options = exec.get('override_options')
  endif
  exec_tgts += { exec.get('name'): executable(
    exec.get('name'),
    exec.get('sources'),
    dependencies: exec.get('deps'),
    cpp_args: exec.get('defines'),
    override_options: exec_override_options,
    install: true,
    install_rpath: exec.get('install_rpath', ''),
  ) }
endforeach

# Ship the ONNX model-provisioning scripts next to the binaries (same dir MistController
# expects its siblings in), so MistProcONNX can locate and run them at runtime via
# Util::getMyPath(). Installed under the prefix, so the Docker image's `COPY /usr/local/`
# picks them up automatically. Only relevant when ONNX support is built.
if have_onnx
  install_data(
    ['scripts/ONNX/prepare_models.sh', 'scripts/ONNX/export_models.py'],
    install_dir: get_option('bindir'),
    install_mode: 'rwxr-xr-x',
  )
  install_data(
    ['scripts/ONNX/README.md', 'scripts/ONNX/RELEASE_CHECKLIST.md',
     'scripts/ONNX/AGPL_DISTRIBUTION.md',
     'scripts/ONNX/dependencies.lock.tsv', 'scripts/ONNX/models.manifest.tsv'],
    install_dir: get_option('bindir'),
    install_mode: 'rw-r--r--',
  )
endif

# Tests may use names in exec_tgts so we load it last
subdir('test')

# Docs
doxygen = find_program('doxygen', required: false)
if doxygen.found()
  doxyfile = configure_file(output: 'Doxyfile', input: 'Doxyfile.in', configuration: {
    'PACKAGE_VERSION': version,
    'RELEASE' : release,
    'DOXY_LAYOUT': meson.project_source_root() + '/DoxygenLayout.xml',
    'INPUT_DIRS': meson.project_source_root() + '/src ' + meson.project_source_root() + '/lib',
  })
  run_target('docs', command: [doxygen, doxyfile])
endif
# Feature summary (printed last so all detection is complete)

# WebRTC data channels depend on both SSL and usrsctp
webrtc_dc_status = 'NO  (requires SSL)'
if usessl
  webrtc_dc_status = have_usrsctp ? 'YES' : 'NO  (disabled: -DNOUSRSCTP=true)'
endif

# RIST reason
rist_status = 'YES'
if get_option('NORIST')
  rist_status = 'NO  (disabled: -DNORIST=true)'
elif not have_librist
  rist_status = 'NO  (librist not found)'
endif

# SRT reason
srt_status = 'YES'
if get_option('NOSRT')
  srt_status = 'NO  (disabled: -DNOSRT=true)'
elif not have_srt
  srt_status = 'NO  (libsrt not found)'
endif

message('')
message('Feature summary')
message('===============')
message('')
message('  Codecs & Processing')
message('    libav (FFmpeg):         ' + (get_option('WITH_AV') ? 'YES' : 'NO  (enable: -DWITH_AV=true)'))
message('    ONNX AI processing:     ' + (have_onnx ? 'YES (profile=' + onnx_profile + ')' : 'NO'))
message('')
message('  Devices & Discovery')
message('    NDI:                    ' + (have_ndi ? 'COMPILED (runtime resolved and reported at startup)' : 'NO  (disabled via -DNONDI)'))
message('    ONVIF camera discovery: ' + (have_libxml2 ? 'YES' : 'NO  (libxml2 not found)'))
message('    V4L2 capture:           ' + (have_v4l2 ? 'YES' : 'NO  (linux/videodev2.h not found)'))
message('')
message('  Protocols')
message('    LLHLS:                  ' + (not get_option('NOLLHLS') ? 'YES' : 'NO  (disabled: -DNOLLHLS=true)'))
message('    RIST:                   ' + rist_status)
message('    SRT:                    ' + srt_status)
message('    SSL/TLS:                ' + (usessl ? 'YES' : 'NO  (disabled: -DNOSSL=true)'))
message('    WebRTC data channels:   ' + webrtc_dc_status)
message('')
message('  System')
message('    Auth:                   ' + (not get_option('NOAUTH') ? 'YES' : 'NO  (disabled: -DNOAUTH=true)'))
message('    Load balancer:          ' + (get_option('LOAD_BALANCE') ? 'YES (WIP)' : 'NO  (enable: -DLOAD_BALANCE=true)'))
message('    QR code (quirc):        ' + (not get_option('NOQUIRC') ? 'YES' : 'NO  (disabled: -DNOQUIRC=true)'))
message('    Shared memory:          ' + (not get_option('NOSHM') ? 'YES' : 'NO  (disabled: -DNOSHM=true)'))
message('    Updater:                ' + (not get_option('NOUPDATE') ? 'YES' : 'NO  (disabled: -DNOUPDATE=true)'))
message('')
