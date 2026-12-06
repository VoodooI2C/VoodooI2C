//
//  VoodooI2CNativeEngine.hpp
//  VoodooI2C
//
//  Created by Alexandre on 10/02/2018.
//  Copyright © 2018 Alexandre Daoud and Kishor Prins. All rights reserved.
//

#ifndef VoodooI2CNativeEngine_hpp
#define VoodooI2CNativeEngine_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>

#include "../VoodooI2CMultitouchInterface.hpp"
#include "../VoodooI2CMultitouchEngine.hpp"

#include "VoodooInputMultitouch/VoodooInputTransducer.h"
#include "VoodooInputMultitouch/VoodooInputMessages.h"

class EXPORT VoodooI2CNativeEngine : public VoodooI2CMultitouchEngine {
    OSDeclareDefaultStructors(VoodooI2CNativeEngine);

    VoodooInputEvent message;
    VoodooI2CMultitouchInterface* parentProvider;
    IOService* voodooInputInstance;

    bool lastIsForceClickEnabled = false;
    AbsoluteTime lastForceClickPropertyUpdateTime;

    bool isForceClickEnabled();

 public:
    bool start(IOService* provider) override;
    void stop(IOService* provider) override;

    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
    bool handleIsOpen(const IOService *forClient) const override;
    void handleClose(IOService *forClient, IOOptionBits options) override;
    void onPropertyChange() override;
    bool willTerminate(IOService* provider, IOOptionBits options) override;

    MultitouchReturn handleInterruptReport(VoodooI2CMultitouchEvent event, AbsoluteTime timestamp) override;

 private:
    struct TrackedContact {
        bool active;
        UInt32 secondaryId;
        UInt32 x;
        UInt32 y;
        UInt8 pressure;
        UInt8 width;
        bool confidence;
        bool supportsPressure;
        UInt32 frameCount;
        AbsoluteTime downTimestamp;
        AbsoluteTime lastTimestamp;
    };

    int stylus_check = 0;
    TrackedContact trackedContacts[VOODOO_INPUT_MAX_TRANSDUCERS];
    bool prevPhysicalButton = false;
    UInt32 lastPrimaryId = 0;
    UInt32 lastPrimaryX = 0;
    UInt32 lastPrimaryY = 0;
    uint64_t eightMsAbs = 0;
    uint64_t minTapWallAbs = 0;
    uint64_t teleportGapAbs = 0;
    uint64_t maxTapHoldAbs = 0;

    IOWorkLoop* engineWorkLoop = nullptr;
    IOTimerEventSource* tapReleaseTimer = nullptr;
    VoodooInputEvent pendingLiftMessage;
    bool pendingLiftValid = false;

    void resetTrackedContacts();
    void flushPendingLift();
    void onTapReleaseTimer(OSObject* owner, IOTimerEventSource* sender);
};

#endif /* VoodooI2CNativeEngine_hpp */
