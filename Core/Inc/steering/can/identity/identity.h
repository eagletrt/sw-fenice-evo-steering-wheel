/*!
 * \file identity.h
 * \date 2026-08-27
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 * \ingroup Core
 *
 * \brief Definitions for the steering wheel identity broadcast.
 *
 * \details Every ECU on the car periodically announces who it is: its FSM
 *     status, its firmware version and the version of the CAN library it
 *     was built against. This module owns the cycle-time bookkeeping for
 *     those three broadcasts.
 */

#ifndef IDENTITY_H
#define IDENTITY_H

#include <stdint.h>

#define IDENTITY_VERSION_MAJOR (0U)
#define IDENTITY_VERSION_MINOR (1U)
#define IDENTITY_VERSION_PATCH (0U)

#ifndef DEFINES_GIT_DIRTY
#error "DEFINES_GIT_DIRTY must be defined in the build system."
#endif

#ifndef DEFINES_GIT_COMMIT
#error "DEFINES_GIT_COMMIT must be defined in the build system."
#endif

#ifndef DEFINES_BUILD_TIME
#error "DEFINES_BUILD_TIME must be defined in the build system."
#endif

#define IDENTITY_VERSION_INFO_DIRTY (DEFINES_GIT_DIRTY)

#define IDENTITY_VERSION_INFO_COMMIT_HASH (DEFINES_GIT_COMMIT)

#define IDENTITY_VERSION_INFO_BUILD_TIME (DEFINES_BUILD_TIME)

/*!
 * \brief Return codes for identity operations.
 */
enum IdentityReturnCode {
    IDENTITY_RC_OK,    /*!< Operation completed successfully. */
    IDENTITY_RC_ERROR, /*!< An error occurred during the operation. */
};

#endif // IDENTITY_H
