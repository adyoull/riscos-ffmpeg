/* vpufw's protocols: FFmpeg's libavformat/protocols.c is compiled again
   with this list in place of the build's (build-apps.sh), so vpufw links
   https and what it uses, not every protocol and, through them, most of
   FFmpeg (19.5 MB instead of a few). */
static const URLProtocol * const url_protocols[] = {
    &ff_http_protocol,
    &ff_https_protocol,
    &ff_tcp_protocol,
    &ff_tls_protocol,
    NULL };
