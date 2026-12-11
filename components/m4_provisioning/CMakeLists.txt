# SPDX-License-Identifier: GPL-3.0-only
# M4-I3 provisioning records.
#
# The state record, the D_UNWRAP storage record and the KEY5 decommission
# planner are platform independent and are also compiled by the host fixtures.
# They depend on the accepted M4-I2 generation policy for C(G) and the model
# interval, but not on the eFuse driver, NVS, flash, OTA or mbedTLS. The device
# AEAD backend, the K_wrap provider and the physical KEY5 adapter arrive in the
# hardware-qualification package. Until then the planner is driven by a
# capability record that reports every irreversible step as disabled.

idf_component_register(
    SRCS
        "m4_provisioning_state.c"
        "m4_unwrap.c"
        "m4_dsign.c"
        "m4_dsign_resume.c"
        "m4_ds_params.c"
        "m4_decommission.c"
        "m4_ota_model.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        m4_generation
)
