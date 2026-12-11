# SPDX-License-Identifier: GPL-3.0-only
# M4-I2 generation policy and transaction state machine.
#
# The policy and transaction sources are platform independent and are also
# compiled by the host fixture. The S3 adapter is read-only in this milestone:
# it reads SECURE_VERSION and its advancement entry point is a stub.

idf_component_register(
    SRCS
        "m4_generation.c"
        "m4_generation_txn.c"
        "m4_generation_s3.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        efuse
)
