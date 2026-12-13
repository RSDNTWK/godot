def can_build(env, platform):
    return env["tls_backend"] == "openssl"


def configure(env):
    pass
