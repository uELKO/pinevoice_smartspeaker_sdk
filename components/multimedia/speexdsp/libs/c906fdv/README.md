libspeexdsp_prebuild.a: the vendor build with all `kiss_fft*` symbols renamed to
`spx_kiss_fft*` (objcopy --redefine-sym). The microwakeword component brings its
own, differently configured kiss_fft under the original names.
