def can_build(env, platform):
    return env["tls_backend"] == "mbedtls"


def configure(env):
    pass
