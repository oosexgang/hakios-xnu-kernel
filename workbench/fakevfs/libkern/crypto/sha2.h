/* SHA-256 as the APFS reader asks it for a sealed volume's nodes: no volume of the tests is sealed, so nobody may ask */
#ifndef FAKEVFS_SHA2_H
#define FAKEVFS_SHA2_H
#include "../../vfs.h"
#define SHA256_DIGEST_LENGTH    32
typedef struct { int unused; } SHA256_CTX;
#define SHA256_Init(context)                    do { (void)(context); panic("SHA-256 of a volume that is not sealed"); } while (0)
#define SHA256_Update(context, data, size)      ((void)(context), (void)(data), (void)(size))
#define SHA256_Final(digest, context)           ((void)(digest), (void)(context))
#endif
