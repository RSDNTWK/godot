# OpenSSL backend

Godot builds use OpenSSL by default for native stream TLS, DTLS, `Crypto`, and
the hashing and encryption used by Godot resources. The build looks for the
SDK under `thirdparty/openssl-build/<platform>-<arch>`. Windows adds `-msvc` or
`-mingw`, Web adds `-threads` or `-nothreads`, and Apple simulator builds add
`-simulator`. Use `openssl_dir=/path/to/sdk` to override this location.

The SDK must target the same platform, architecture, and runtime as Godot.
Supply `include/openssl` and the static `libssl` and `libcrypto` archives in
the SDK's `lib` directory. Use `.lib` archives for MSVC and `.a` archives for
other toolchains. Use `tls_backend=mbedtls` for an explicit rollback build.

Use a patched OpenSSL 3.5 LTS release. Build a separate SDK for each Android ABI
and for each Web thread mode. Preserve the distribution's existing Linux sysroot
baseline when building the Linux SDK. Link the SDK statically and include its
license and copyright notices when distributing an OpenSSL build.

Godot uses the backend for native HTTPS and secure WebSockets, including HTTPS
requests made by the FFmpeg media integration through Godot's HTTP client.
Browsers govern the TLS policy for Web exports. A Web application that requires
post-quantum key exchange must also enforce it at the listening server.

An application can require a specific native WebSocket TLS 1.3 key exchange
group on both ends of a connection:

```gdscript
var socket := WebSocketPeer.new()
var tls := TLSOptions.client()
var error := tls.set_post_quantum_groups(PackedStringArray(["X25519MLKEM768"]))
if error == OK:
    error = socket.connect_to_url("wss://example.com", tls)
```

Pass equivalent options from `TLSOptions.server(key, certificate)` to the native
WebSocket server. Both endpoints still use their regular certificate settings.
