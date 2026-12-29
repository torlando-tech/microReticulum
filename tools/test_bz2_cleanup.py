Import("env")

# Wrap only the suite that observes decoder cleanup. Other test executables do
# not define the wrapper and must retain the normal bzip2 link.
if (env.get("PIOPLATFORM") == "native"
        and env.get("BUILD_TYPE") == "test"
        and env.get("PIOTEST_RUNNING_NAME") == "test_resource_advertisement"):
    env.Append(LINKFLAGS=["-Wl,--wrap=BZ2_bzDecompressEnd"])
