# Headers of others

What `c/nvenc.c` and `c/amf.c` are compiled with. They're headers only: the libraries they describe come with the graphics driver, and are looked for as the program runs. Both are under the MIT licence, whose text is beside them.

| Folder | From | Version |
| --- | --- | --- |
| `nvenc` | `include/ffnvcodec/nvEncodeAPI.h` of FFmpeg's nv-codec-headers, tag `n13.0.19.0` | NVENC 13.0, which NVIDIA's drivers have from 570 on |
| `amf` | `amf/public/include` of GPUOpen's AMF, without what the encoder's headers don't use | 1.5.3 |

The files are as they came. A newer `nvEncodeAPI.h` needs a newer driver, since a driver refuses every struct newer than itself, and an older one runs on older drivers.
