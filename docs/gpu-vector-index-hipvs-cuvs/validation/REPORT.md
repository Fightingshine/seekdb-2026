# AMD fixed-configuration validation report

Validation is in progress on 2026-10-29. This report will be finalized with the
new candidate's measurements and source/binary identities. No official score or
Hidden/gpu_path pass is claimed by the current development measurements.

The Linux thread runtime now recovers from pthread_create EINVAL caused by
startup libraries' static TLS exceeding a caller-supplied small stack. A real
Linux TLS regression and the existing host contract suite pass (9/9). The
complete TRACE=OFF observer can now start under ROCm 7.2.4 rocprofv3 and perform
250K-row GPU construction, search and snapshot reload in the preflight check.

All new full measurements use the official ef_search=64, fresh data directories,
FP32-preserving inputs and individual Top-10/100 SQL requests. Older ef_search=200
or TRACE=ON measurements are excluded. Public NYTimes is explicitly a proxy,
not official Hidden data. The final platform gate remains authoritative.
