ARG BASE=ubuntu:24.04
FROM ${BASE}
LABEL org.opencontainers.image.title="AMD Vega 20 HIP + ROCm runtime" local.hip="7.17 KPACK" local.math="10.2.0a20261022" local.arch="gfx906"
COPY prefix/ /opt/gfx906/
ENV LD_LIBRARY_PATH=/opt/gfx906/lib ROCBLAS_TENSILE_LIBPATH=/opt/gfx906/lib/rocblas/library ROCM_PATH=/opt/gfx906 HOME=/tmp PATH=/opt/gfx906/bin:$PATH
WORKDIR /opt/gfx906
USER 1000:1000
RUN sha256sum --quiet -c SHA256SUMS
CMD ["/opt/gfx906/validation/accept.sh"]
