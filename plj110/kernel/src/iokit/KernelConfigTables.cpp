/*
 * Copyright (c) 1998-2012 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * NOTICE: This file was modified by SPARTA, Inc. in 2005 to introduce
 * support for mandatory and extensible security protections.  This notice
 * is included in support of clause 2.2 (b) of the Apple Public License,
 * Version 2.0.
 */

const char * gIOKernelConfigTables =
    "("
#if defined(ARM64_BOARD_CONFIG_PLJ110)
    "   {"
    "     'IOClass'         = PLJ110PlatformExpert;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IONameMatch'     = 'xiaomi,plj110';"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110CPU;"
    "     'IOProviderClass' = IOPlatformDevice;"
    "     'IONameMatch'     = 'qcom,kryo470';"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    "   {"
    "     'IOClass'         = IONetworkStack;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = IONetworkStack;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110USBDevice;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110USBDevice;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110BluetoothTransport;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110BluetoothTransport;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Audio;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Audio;"
    "   },"
    "   {"
    "     'IOClass'         = AppleKeyStore;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = AppleKeyStore;"
    "   },"
    "   {"
    "     'IOClass'         = IOWatchdog;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = IOWatchdog;"
    "   },"
    "   {"
    "     'IOClass'         = IOCoreSurfaceRoot;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = IOCoreSurfaceRoot;"
    "   },"
    "   {"
    "     'IOClass'         = AppleM2ScalerCSCDriver;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = AppleM2ScalerCSCDriver;"
    "   },"
    "   {"
    "     'IOClass'         = AppleCLCD;"
    "     'IOProviderClass' = IOPlatformDevice;"
    "     'IONameMatch'     = 'plj110,display';"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110HIDButtons;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110HIDButtons;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110HIDTouch;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110HIDTouch;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Barometer;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Barometer;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Proximity;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Proximity;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110AmbientLight;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110AmbientLight;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Accelerometer;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Accelerometer;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Gyro;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Gyro;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Compass;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Compass;"
    "   },"
    "   {"
    "     'IOClass'         = PLJ110Battery;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = PLJ110Battery;"
    "   },"
#endif
    "   {"
    "     'IOClass'         = IOPanicPlatform;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IOProbeScore'    = 0:32;"
    "   }"
    ")";
