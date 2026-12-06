//
//  VoodooI2CNativeEngine.cpp
//  VoodooI2C
//
//  Created by Alexandre on 10/02/2018.
//  Copyright © 2018 Alexandre Daoud and Kishor Prins. All rights reserved.
//

#include "VoodooI2CNativeEngine.hpp"

#define super VoodooI2CMultitouchEngine
OSDefineMetaClassAndStructors(VoodooI2CNativeEngine, VoodooI2CMultitouchEngine);

void VoodooI2CNativeEngine::resetTrackedContacts() {
    if (tapReleaseTimer)
        tapReleaseTimer->cancelTimeout();
    pendingLiftValid = false;
    memset(&pendingLiftMessage, 0, sizeof(pendingLiftMessage));
    memset(trackedContacts, 0, sizeof(trackedContacts));
    prevPhysicalButton = false;
    lastPrimaryId = 0;
    lastPrimaryX = 0;
    lastPrimaryY = 0;
}

void VoodooI2CNativeEngine::flushPendingLift() {
    if (!pendingLiftValid)
        return;
    if (tapReleaseTimer)
        tapReleaseTimer->cancelTimeout();
    pendingLiftValid = false;
    if (voodooInputInstance) {
        AbsoluteTime now_abs;
        clock_get_uptime(&now_abs);
        if (now_abs > pendingLiftMessage.timestamp)
            pendingLiftMessage.timestamp = now_abs;
        for (int i = 0; i < pendingLiftMessage.contact_count && i < VOODOO_INPUT_MAX_TRANSDUCERS; i++)
            pendingLiftMessage.transducers[i].timestamp = pendingLiftMessage.timestamp;
        super::messageClient(kIOMessageVoodooInputMessage, voodooInputInstance, &pendingLiftMessage, sizeof(VoodooInputEvent));
    }
}

void VoodooI2CNativeEngine::onTapReleaseTimer(OSObject* owner, IOTimerEventSource* sender) {
    flushPendingLift();
}

MultitouchReturn VoodooI2CNativeEngine::handleInterruptReport(VoodooI2CMultitouchEvent event, AbsoluteTime timestamp) {
    if (!voodooInputInstance || !event.transducers) {
        return MultitouchReturnContinue;
    }

    if (pendingLiftValid) {
        flushPendingLift();
    }

    VoodooI2CDigitiserTransducer* firstTransducer = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(0));
    if (!firstTransducer)
        return MultitouchReturnBreak;

    stylus_check = (firstTransducer->type == kDigitiserTransducerStylus) ? 1 : 0;

    bool hasSecondary = firstTransducer->has_secondary_button;
    bool physBtn = (firstTransducer->physical_button.value() & 0x1) != 0;
    int totalTransducers = static_cast<int>(event.transducers->getCount());

    for (int idx = stylus_check; idx < totalTransducers; idx++) {
        VoodooI2CDigitiserTransducer* t = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(idx));
        if (t && (t->physical_button.value() & 0x1) != 0)
            physBtn = true;
    }

    struct RawFinger {
        UInt32 secondaryId;
        UInt32 x;
        UInt32 y;
        UInt8 pressure;
        UInt8 width;
        bool confidence;
        bool hasRealPressure;
    };

    RawFinger cur[VOODOO_INPUT_MAX_TRANSDUCERS];
    int curCount = 0;
    int maxAllowed = event.contact_count;
    if (maxAllowed > VOODOO_INPUT_MAX_TRANSDUCERS)
        maxAllowed = VOODOO_INPUT_MAX_TRANSDUCERS;
    UInt16 usedVInputSlotsMask = 0;

    for (int idx = stylus_check; idx < totalTransducers && curCount < maxAllowed; idx++) {
        VoodooI2CDigitiserTransducer* t = OSDynamicCast(VoodooI2CDigitiserTransducer, event.transducers->getObject(idx));
        if (!t || !t->is_valid || t->type != kDigitiserTransducerFinger)
            continue;
        if (!t->tip_switch.value())
            continue;

        UInt32 cid = t->secondary_id;
        UInt16 viSlot = static_cast<UInt16>(cid % 15);
        if (usedVInputSlotsMask & (1U << viSlot))
            continue;
        usedVInputSlotsMask |= (1U << viSlot);

        RawFinger& rf = cur[curCount++];
        rf.secondaryId = cid;
        rf.x = t->coordinates.x.value();
        rf.y = t->coordinates.y.value();
        rf.confidence = (t->confidence.value() != 0);
        rf.hasRealPressure = (t->pressure_physical_max > 0);
        rf.pressure = rf.hasRealPressure ? static_cast<UInt8>(t->tip_pressure.value()) : 0;
        rf.width = rf.hasRealPressure ? static_cast<UInt8>(t->tip_pressure.value() / 2) : 0;
    }

    // Keep primary finger active if capacitive contact momentarily drops while clickpad button is held.
    if (curCount == 0 && physBtn) {
        for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
            if (trackedContacts[s].active && trackedContacts[s].secondaryId == lastPrimaryId) {
                RawFinger& rf = cur[curCount++];
                rf.secondaryId = trackedContacts[s].secondaryId;
                rf.x = trackedContacts[s].x;
                rf.y = trackedContacts[s].y;
                rf.confidence = trackedContacts[s].confidence;
                rf.hasRealPressure = trackedContacts[s].supportsPressure;
                rf.pressure = trackedContacts[s].pressure;
                rf.width = trackedContacts[s].width;
                usedVInputSlotsMask |= (1U << (rf.secondaryId % 15));
                break;
            }
        }
    }

    // Discontinuity guard: if a lift report was missed and the same ContactID reappears across
    // the pad after >120 ms of silence, emit a lift-off at the old position first so VoodooInput
    // starts the new touch as MT2 state=3 instead of jumping the cursor.
    if (!physBtn && !prevPhysicalButton && curCount > 0) {
        UInt32 jumpThresh = (parentProvider && parentProvider->logical_max_x > 400) ?
            (parentProvider->logical_max_x / 6) : 250;
        int forcedLiftCount = 0;
        memset(&message, 0, sizeof(message));
        AbsoluteTime liftTs = (timestamp > eightMsAbs) ? (timestamp - eightMsAbs) : timestamp;
        message.timestamp = liftTs;

        for (int i = 0; i < curCount; i++) {
            for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
                TrackedContact& tc = trackedContacts[s];
                if (!tc.active || tc.secondaryId != cur[i].secondaryId)
                    continue;
                uint64_t dtAbs = (timestamp > tc.lastTimestamp) ? (timestamp - tc.lastTimestamp) : 0;
                UInt32 dx = (cur[i].x > tc.x) ? (cur[i].x - tc.x) : (tc.x - cur[i].x);
                UInt32 dy = (cur[i].y > tc.y) ? (cur[i].y - tc.y) : (tc.y - cur[i].y);
                if (dtAbs > teleportGapAbs && (dx + dy) > jumpThresh) {
                    VoodooInputTransducer& out = message.transducers[forcedLiftCount++];
                    out.timestamp = liftTs;
                    out.secondaryId = tc.secondaryId;
                    out.type = VoodooInputTransducerType::FINGER;
                    out.isValid = true;
                    out.isTransducerActive = false;
                    out.isPhysicalButtonDown = false;
                    out.fingerType = tc.confidence ? kMT2FingerTypeIndexFinger : kMT2FingerTypePalm;
                    out.supportsPressure = false;
                    out.currentCoordinates = { tc.x, tc.y, 0, 0 };
                    out.previousCoordinates = { tc.x, tc.y, 0, 0 };
                    tc.active = false;
                }
                break;
            }
        }
        if (forcedLiftCount > 0) {
            for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS && forcedLiftCount < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
                TrackedContact& tc = trackedContacts[s];
                if (!tc.active)
                    continue;
                bool stillCur = false;
                for (int i = 0; i < curCount; i++) {
                    if (cur[i].secondaryId == tc.secondaryId) {
                        stillCur = true;
                        break;
                    }
                }
                if (!stillCur) {
                    VoodooInputTransducer& out = message.transducers[forcedLiftCount++];
                    out.timestamp = liftTs;
                    out.secondaryId = tc.secondaryId;
                    out.type = VoodooInputTransducerType::FINGER;
                    out.isValid = true;
                    out.isTransducerActive = false;
                    out.isPhysicalButtonDown = false;
                    out.fingerType = tc.confidence ? kMT2FingerTypeIndexFinger : kMT2FingerTypePalm;
                    out.supportsPressure = false;
                    out.currentCoordinates = { tc.x, tc.y, 0, 0 };
                    out.previousCoordinates = { tc.x, tc.y, 0, 0 };
                    tc.active = false;
                }
            }
            message.contact_count = forcedLiftCount;
            super::messageClient(kIOMessageVoodooInputMessage, voodooInputInstance, &message, sizeof(VoodooInputEvent));
        }
    }

    // Multi-finger simultaneous button press phasing: emit one touch-down frame before asserting
    // physical button when >=2 new fingers arrive in the same packet as Button=1.
    if (curCount >= 2 && physBtn && !prevPhysicalButton) {
        bool hasNewFinger = false;
        for (int i = 0; i < curCount; i++) {
            bool known = false;
            for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
                if (trackedContacts[s].active && trackedContacts[s].secondaryId == cur[i].secondaryId) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                hasNewFinger = true;
                break;
            }
        }
        if (hasNewFinger) {
            AbsoluteTime preTs = (timestamp > eightMsAbs) ? (timestamp - eightMsAbs) : timestamp;
            memset(&message, 0, sizeof(message));
            message.timestamp = preTs;
            for (int i = 0; i < curCount; i++) {
                TrackedContact* found = nullptr;
                TrackedContact* freeSlot = nullptr;
                for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
                    if (trackedContacts[s].active && trackedContacts[s].secondaryId == cur[i].secondaryId) {
                        found = &trackedContacts[s];
                        break;
                    }
                    if (!trackedContacts[s].active && !freeSlot)
                        freeSlot = &trackedContacts[s];
                }
                if (!found && freeSlot) {
                    freeSlot->active = true;
                    freeSlot->secondaryId = cur[i].secondaryId;
                    freeSlot->x = cur[i].x;
                    freeSlot->y = cur[i].y;
                    freeSlot->pressure = cur[i].pressure;
                    freeSlot->width = cur[i].width;
                    freeSlot->confidence = cur[i].confidence;
                    freeSlot->supportsPressure = cur[i].hasRealPressure;
                    freeSlot->frameCount = 1;
                    freeSlot->downTimestamp = preTs;
                    freeSlot->lastTimestamp = preTs;
                }
                VoodooInputTransducer& out = message.transducers[i];
                out.timestamp = preTs;
                out.secondaryId = cur[i].secondaryId;
                out.type = VoodooInputTransducerType::FINGER;
                out.isValid = true;
                out.isTransducerActive = true;
                out.isPhysicalButtonDown = false;
                out.fingerType = cur[i].confidence ? static_cast<MT2FingerType>(kMT2FingerTypeIndexFinger + (i % 4)) : kMT2FingerTypePalm;
                out.supportsPressure = cur[i].hasRealPressure;
                out.currentCoordinates = { cur[i].x, cur[i].y, cur[i].pressure, cur[i].width };
                out.previousCoordinates = { cur[i].x, cur[i].y, cur[i].pressure, cur[i].width };
            }
            message.contact_count = curCount;
            super::messageClient(kIOMessageVoodooInputMessage, voodooInputInstance, &message, sizeof(VoodooInputEvent));
        }
    }

    // Stationary & sub-18ms tap completion for Precision Touchpads.
    AbsoluteTime effectiveTs = timestamp;
    bool deferTapLift = false;
    UInt32 deferMs = 0;

    if (curCount == 0 && !physBtn && !prevPhysicalButton) {
        int prevActiveCount = 0;
        bool allConfidentTap = true;
        bool allSingleFrame = true;
        AbsoluteTime earliestDown = timestamp;

        for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
            const TrackedContact& tc = trackedContacts[s];
            if (!tc.active)
                continue;
            prevActiveCount++;
            uint64_t holdAbs = (timestamp > tc.downTimestamp) ? (timestamp - tc.downTimestamp) : 0;
            if (!tc.confidence || holdAbs > maxTapHoldAbs)
                allConfidentTap = false;
            if (tc.frameCount != 1)
                allSingleFrame = false;
            if (prevActiveCount == 1 || tc.downTimestamp < earliestDown)
                earliestDown = tc.downTimestamp;
        }

        if (prevActiveCount >= 1 && prevActiveCount <= 3 && allConfidentTap) {
            if (allSingleFrame) {
                AbsoluteTime midTs = earliestDown + eightMsAbs;
                if (timestamp > earliestDown + (eightMsAbs * 2))
                    midTs = timestamp - eightMsAbs;
                effectiveTs = (timestamp >= midTs + eightMsAbs) ? timestamp : (midTs + eightMsAbs);

                memset(&message, 0, sizeof(message));
                message.timestamp = midTs;
                int midIdx = 0;
                for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS && midIdx < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
                    TrackedContact& tc = trackedContacts[s];
                    if (!tc.active)
                        continue;
                    tc.frameCount++;
                    tc.lastTimestamp = midTs;
                    VoodooInputTransducer& out = message.transducers[midIdx];
                    out.timestamp = midTs;
                    out.secondaryId = tc.secondaryId;
                    out.type = VoodooInputTransducerType::FINGER;
                    out.isValid = true;
                    out.isTransducerActive = true;
                    out.isPhysicalButtonDown = false;
                    out.fingerType = static_cast<MT2FingerType>(kMT2FingerTypeIndexFinger + (midIdx % 4));
                    out.supportsPressure = tc.supportsPressure;
                    out.currentCoordinates = { tc.x, tc.y, tc.pressure, tc.width };
                    out.previousCoordinates = { tc.x, tc.y, tc.pressure, tc.width };
                    midIdx++;
                }
                message.contact_count = midIdx;
                super::messageClient(kIOMessageVoodooInputMessage, voodooInputInstance, &message, sizeof(VoodooInputEvent));
            }

            AbsoluteTime nowAbs;
            clock_get_uptime(&nowAbs);
            uint64_t wallHoldAbs = (nowAbs > earliestDown) ? (nowAbs - earliestDown) : 0;
            if (tapReleaseTimer && wallHoldAbs < minTapWallAbs) {
                uint64_t remNs = 0;
                absolutetime_to_nanoseconds(minTapWallAbs - wallHoldAbs, &remNs);
                deferMs = static_cast<UInt32>((remNs + 999999ULL) / 1000000ULL);
                if (deferMs < 6)
                    deferMs = 6;
                if (deferMs > 25)
                    deferMs = 25;
                deferTapLift = true;
            }
        }
    }

    memset(&message, 0, sizeof(message));
    message.timestamp = effectiveTs;
    int outIdx = 0;

    for (int i = 0; i < curCount && outIdx < VOODOO_INPUT_MAX_TRANSDUCERS; i++) {
        TrackedContact* found = nullptr;
        TrackedContact* freeSlot = nullptr;
        for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
            if (trackedContacts[s].active && trackedContacts[s].secondaryId == cur[i].secondaryId) {
                found = &trackedContacts[s];
                break;
            }
            if (!trackedContacts[s].active && !freeSlot) {
                freeSlot = &trackedContacts[s];
            }
        }

        UInt32 prevX = cur[i].x;
        UInt32 prevY = cur[i].y;
        UInt8 prevP = cur[i].pressure;
        UInt8 prevW = cur[i].width;

        if (found) {
            prevX = found->x;
            prevY = found->y;
            prevP = found->pressure;
            prevW = found->width;
            found->x = cur[i].x;
            found->y = cur[i].y;
            found->pressure = cur[i].pressure;
            found->width = cur[i].width;
            found->confidence = cur[i].confidence;
            found->supportsPressure = cur[i].hasRealPressure;
            found->frameCount++;
            found->lastTimestamp = effectiveTs;
        } else if (freeSlot) {
            AbsoluteTime nowDown;
            clock_get_uptime(&nowDown);
            freeSlot->active = true;
            freeSlot->secondaryId = cur[i].secondaryId;
            freeSlot->x = cur[i].x;
            freeSlot->y = cur[i].y;
            freeSlot->pressure = cur[i].pressure;
            freeSlot->width = cur[i].width;
            freeSlot->confidence = cur[i].confidence;
            freeSlot->supportsPressure = cur[i].hasRealPressure;
            freeSlot->frameCount = 1;
            freeSlot->downTimestamp = nowDown;
            freeSlot->lastTimestamp = effectiveTs;
        }

        if (i == 0) {
            lastPrimaryId = cur[i].secondaryId;
            lastPrimaryX = cur[i].x;
            lastPrimaryY = cur[i].y;
        }

        VoodooInputTransducer& out = message.transducers[outIdx];
        out.timestamp = effectiveTs;
        out.secondaryId = cur[i].secondaryId;
        out.type = VoodooInputTransducerType::FINGER;
        out.isValid = true;
        out.isTransducerActive = true;
        out.isPhysicalButtonDown = (i == 0) ? physBtn : false;
        out.fingerType = cur[i].confidence ? static_cast<MT2FingerType>(kMT2FingerTypeIndexFinger + (i % 4)) : kMT2FingerTypePalm;
        out.supportsPressure = cur[i].hasRealPressure;
        out.currentCoordinates = { cur[i].x, cur[i].y, cur[i].pressure, cur[i].width };
        out.previousCoordinates = { prevX, prevY, prevP, prevW };
        outIdx++;
    }

    for (int s = 0; s < VOODOO_INPUT_MAX_TRANSDUCERS; s++) {
        TrackedContact& tc = trackedContacts[s];
        if (!tc.active)
            continue;
        bool stillActive = false;
        for (int i = 0; i < curCount; i++) {
            if (cur[i].secondaryId == tc.secondaryId) {
                stillActive = true;
                break;
            }
        }
        if (stillActive)
            continue;

        tc.active = false;
        UInt16 viSlot = static_cast<UInt16>(tc.secondaryId % 15);
        if ((usedVInputSlotsMask & (1U << viSlot)) || outIdx >= VOODOO_INPUT_MAX_TRANSDUCERS)
            continue;
        usedVInputSlotsMask |= (1U << viSlot);

        VoodooInputTransducer& out = message.transducers[outIdx];
        out.timestamp = effectiveTs;
        out.secondaryId = tc.secondaryId;
        out.type = VoodooInputTransducerType::FINGER;
        out.isValid = true;
        out.isTransducerActive = false;
        out.isPhysicalButtonDown = false;
        out.fingerType = tc.confidence ? static_cast<MT2FingerType>(kMT2FingerTypeIndexFinger + (outIdx % 4)) : kMT2FingerTypePalm;
        out.supportsPressure = false;
        out.currentCoordinates = { tc.x, tc.y, 0, 0 };
        out.previousCoordinates = { tc.x, tc.y, 0, 0 };
        outIdx++;
    }

    if (outIdx == 0 && (physBtn || prevPhysicalButton)) {
        VoodooInputTransducer& out = message.transducers[outIdx++];
        out.timestamp = effectiveTs;
        out.secondaryId = lastPrimaryId;
        out.type = VoodooInputTransducerType::FINGER;
        out.isValid = true;
        out.isTransducerActive = physBtn;
        out.isPhysicalButtonDown = physBtn;
        out.fingerType = kMT2FingerTypeIndexFinger;
        out.supportsPressure = false;
        out.currentCoordinates = { lastPrimaryX, lastPrimaryY, 0, 0 };
        out.previousCoordinates = { lastPrimaryX, lastPrimaryY, 0, 0 };
    }

    prevPhysicalButton = physBtn;

    // Assign thumb for 4+ finger pinch/spread, or when holding physical button with a bottom-zone
    // thumb plus a vertically separated upper finger (never on 1F clicks or side-by-side 2F right-clicks).
    if (curCount >= 4 || (physBtn && curCount >= 2)) {
        UInt32 y_max = 0;
        UInt32 y_min = 0xFFFFFFFFU;
        int thumb_index = -1;
        for (int i = 0; i < curCount; i++) {
            VoodooInputTransducer& inputTransducer = message.transducers[i];
            if (inputTransducer.isValid && inputTransducer.fingerType != kMT2FingerTypePalm) {
                if (inputTransducer.currentCoordinates.y < y_min)
                    y_min = inputTransducer.currentCoordinates.y;
                if (thumb_index < 0 || inputTransducer.currentCoordinates.y >= y_max) {
                    y_max = inputTransducer.currentCoordinates.y;
                    thumb_index = i;
                }
            }
        }
        UInt32 minThumbSep = (parentProvider && parentProvider->logical_max_y > 200) ?
            (parentProvider->logical_max_y / 4) : 200;
        if (thumb_index >= 0 && (curCount >= 4 || (y_max >= y_min && (y_max - y_min) > minThumbSep))) {
            message.transducers[thumb_index].fingerType = kMT2FingerTypeThumb;
        }
    }

    if (outIdx > 0) {
        message.contact_count = outIdx;
        if (deferTapLift && tapReleaseTimer) {
            pendingLiftMessage = message;
            pendingLiftValid = true;
            tapReleaseTimer->setTimeoutMS(deferMs);
        } else {
            super::messageClient(kIOMessageVoodooInputMessage, voodooInputInstance, &message, sizeof(VoodooInputEvent));
        }
    }

    if (hasSecondary) {
        RelativePointerEvent buttonEvent;
        buttonEvent.dx = 0;
        buttonEvent.dy = 0;
        buttonEvent.buttons = event.external_buttons;
        buttonEvent.timestamp = effectiveTs;
        super::messageClient(kIOMessageVoodooTrackpointRelativePointer, voodooInputInstance, &buttonEvent, sizeof(buttonEvent));
    }
    return MultitouchReturnBreak;
}

bool VoodooI2CNativeEngine::start(IOService* provider) {
    parentProvider = OSDynamicCast(VoodooI2CMultitouchInterface, provider);
    if (!parentProvider)
        return false;

    voodooInputInstance = nullptr;
    stylus_check = 0;
    resetTrackedContacts();
    nanoseconds_to_absolutetime(8000000ULL, &eightMsAbs);
    nanoseconds_to_absolutetime(24000000ULL, &minTapWallAbs);
    nanoseconds_to_absolutetime(120000000ULL, &teleportGapAbs);
    nanoseconds_to_absolutetime(350000000ULL, &maxTapHoldAbs);

    // Populate properties before super::start() calls registerService() so VoodooInput matching
    // never races against missing VoodooInputSupported / dimension properties at boot.
    setProperty(VOODOO_INPUT_LOGICAL_MAX_X_KEY, parentProvider->logical_max_x, 32);
    setProperty(VOODOO_INPUT_LOGICAL_MAX_Y_KEY, parentProvider->logical_max_y, 32);
    setProperty(VOODOO_INPUT_PHYSICAL_MAX_X_KEY, parentProvider->physical_max_x, 32);
    setProperty(VOODOO_INPUT_PHYSICAL_MAX_Y_KEY, parentProvider->physical_max_y, 32);
    setProperty("VoodooInputSupported", kOSBooleanTrue);

    if (!super::start(provider))
        return false;

    engineWorkLoop = getWorkLoop();
    if (engineWorkLoop) {
        engineWorkLoop->retain();
        tapReleaseTimer = IOTimerEventSource::timerEventSource(
            this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &VoodooI2CNativeEngine::onTapReleaseTimer));
        if (tapReleaseTimer) {
            if (engineWorkLoop->addEventSource(tapReleaseTimer) != kIOReturnSuccess) {
                OSSafeReleaseNULL(tapReleaseTimer);
            }
        }
    }

    registerService();
    return true;
}

bool VoodooI2CNativeEngine::isForceClickEnabled() {
    AbsoluteTime now_abs;
    uint64_t diff_ns;
    clock_get_uptime(&now_abs);
    absolutetime_to_nanoseconds(now_abs - lastForceClickPropertyUpdateTime, &diff_ns);

    if (diff_ns < 1e9) {
        lastForceClickPropertyUpdateTime = now_abs;
        return lastIsForceClickEnabled;
    }

    OSDictionary* dict = OSDynamicCast(OSDictionary, this->getProperty("MultitouchPreferences", gIOServicePlane, kIORegistryIterateRecursively));
    if (!dict) {
        return lastIsForceClickEnabled;
    }
    if (OSCollectionIterator* i = OSCollectionIterator::withCollection(dict)) {
        while (OSSymbol* key = OSDynamicCast(OSSymbol, i->getNextObject())) {
            if (key->isEqualTo("Clicking")) {
                OSBoolean *boolValue;
                OSNumber *numValue;
                if ((boolValue = OSDynamicCast(OSBoolean, dict->getObject(key))) != nullptr) {
                    if (!boolValue->getValue()) {
                        lastIsForceClickEnabled = false;
                        break;
                    }
                } else if ((numValue = OSDynamicCast(OSNumber, dict->getObject(key))) != nullptr && !numValue->unsigned64BitValue()) {
                    lastIsForceClickEnabled = false;
                    break;
                }
            }
            if (key->isEqualTo("ForceSuppressed")) {
                OSBoolean* value = OSDynamicCast(OSBoolean, dict->getObject(key));
                if (value != nullptr) {
                    lastIsForceClickEnabled = !value->getValue();
                }
            }
        }
        i->release();
    }

    lastForceClickPropertyUpdateTime = now_abs;
    return lastIsForceClickEnabled;
}

void VoodooI2CNativeEngine::onPropertyChange() {
    if (voodooInputInstance) {
        super::messageClient(kIOMessageVoodooInputUpdatePropertiesNotification, voodooInputInstance);
    }
}

void VoodooI2CNativeEngine::stop(IOService* provider) {
    resetTrackedContacts();
    if (tapReleaseTimer) {
        tapReleaseTimer->cancelTimeout();
        if (engineWorkLoop)
            engineWorkLoop->removeEventSource(tapReleaseTimer);
        OSSafeReleaseNULL(tapReleaseTimer);
    }
    OSSafeReleaseNULL(engineWorkLoop);
    super::stop(provider);
}

bool VoodooI2CNativeEngine::handleOpen(IOService *forClient, IOOptionBits options, void *arg) {
    if (forClient && forClient->getProperty(VOODOO_INPUT_IDENTIFIER)) {
        voodooInputInstance = forClient;
        voodooInputInstance->retain();
        resetTrackedContacts();
        return true;
    }
    return false;
}

bool VoodooI2CNativeEngine::handleIsOpen(const IOService *forClient) const {
    return voodooInputInstance != nullptr && forClient == voodooInputInstance;
}

void VoodooI2CNativeEngine::handleClose(IOService *forClient, IOOptionBits options) {
    if (voodooInputInstance && forClient == voodooInputInstance) {
        resetTrackedContacts();
        OSSafeReleaseNULL(voodooInputInstance);
    }
}

bool VoodooI2CNativeEngine::willTerminate(IOService *provider, IOOptionBits options) {
    resetTrackedContacts();
    return super::willTerminate(provider, options);
}
