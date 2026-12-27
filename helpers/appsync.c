/*
 * appsync: installing apps that aren't signed by Apple, as AppSync did on
 * jailbroken iOS 6. Apple's servers that signed and sold iOS 6 apps are
 * gone, so the apps that can still be installed are unsigned, self-signed
 * or re-signed ones.
 *
 * Built as helpers/inject-installd.dylib: libemuload loads it into installd
 * and sends installd's libmis signature check here
 * (MISValidateSignatureAndCopyInfo). libmis decides first; if it refuses,
 * the app is accepted without signer details, which installd takes as
 * validated (it returns early when no info dictionary comes back). The
 * kernel doesn't enforce signatures here either (amfi_get_out_of_my_way=1,
 * cs_enforcement_disable=1 in tools/run.sh).
 */
#include <stddef.h>
#include "emu.h"

typedef const void *CFTypeRef;

int emuhook_MISValidateSignatureAndCopyInfo(CFTypeRef path, CFTypeRef opts,
                                            CFTypeRef *info,
                                            int (*orig)(CFTypeRef, CFTypeRef,
                                                        CFTypeRef *))
{
    int r = orig ? orig(path, opts, info) : 1;

    if (r) {
        emu_log("appsync: accepting an app libmis refused\n");
        if (info) {
            *info = NULL;
        }
        r = 0;
    }
    return r;
}
