process_common = static_library('mist_process_common',
                            output_ebml_cpp,
                            input_ebml_cpp,
                            input_cpp,
                            output_http_cpp,
                            output_cpp,
                            io_cpp,
                            header_tgts,
                            dependencies: libmist_dep,
                            install: false,
)
process_common_dep = declare_dependency(link_with: process_common)

executables += {
    'name' : 'MistProcFFMPEG',
    'sources' : [
        files('process.hpp', 'process_ffmpeg.cpp'),
        header_tgts
    ],
    'deps' :[libmist_dep, process_common_dep],
    'defines': [],
}

executables += {
    'name' : 'MistProcMKVExec',
    'sources' : [
        files('process.hpp', 'process_exec.cpp'),
        header_tgts
    ],
    'deps' :[libmist_dep, process_common_dep],
    'defines': [],
}

executables += {
    'name' : 'MistProcLivepeer',
    'sources' : [
        files('process.hpp', 'process_livepeer.cpp'),
        input_cpp,
        output_http_cpp,
        output_ts_base_cpp,
        output_cpp,
        io_cpp,
        header_tgts
    ],
    'deps' :[libmist_dep],
    'defines': [],
}

executables += {
    'name' : 'MistProcComposer',
    'sources' : [
        files('process.hpp', 'process_composer.cpp'),
        header_tgts,
        io_cpp,
        input_cpp,
        output_cpp,
    ],
    'deps' :[libmist_dep],
    'defines': [],
}

if get_option('WITH_AV')
    executables += {
        'name' : 'MistProcAV',
        'sources' : [
            files('process.hpp', 'process_av.cpp'),
            header_tgts,
            io_cpp,
            input_cpp,
            output_cpp,
        ],
        'deps' :[libmist_dep, av_codec_map_dep],
        'defines': [],
    }
    executables += {
        'name' : 'MistProcThumbs',
        'sources' : [
            files('process.hpp', 'process_thumbs.cpp', 'thumbnail_artifacts.cpp', 'thumbnail_pixels.cpp'),
            header_tgts,
            io_cpp,
            input_cpp,
            output_cpp,
        ],
        'deps' :[libmist_dep, av_codec_map_dep],
        'defines': [],
    }
endif

executables += {
    'name' : 'MistProcTSDemux',
    'sources' : [
        files('process_tsdemux.cpp'),
        input_cpp,
        output_cpp,
        io_cpp,
        header_tgts
    ],
    'deps' :[libmist_dep],
    'defines': [],
}

if have_onnx
  executables += {
    'name'   : 'MistProcONNX',
    'sources': [
      files('process.hpp', 'process_onnx.cpp', 'process_onnx_audio.cpp'),
      input_cpp,
      output_cpp,
      io_cpp,
      header_tgts
    ],
    'deps'   : [ libmist_dep, process_common_dep, onnx_dep, onnx_libs ],
    'defines': onnx_defines,
    'override_options': onnx_cpp_std,
    'install_rpath': onnx_rpath,
  }
endif
