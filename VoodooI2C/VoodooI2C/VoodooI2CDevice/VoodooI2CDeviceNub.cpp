//
//  VoodooI2CDeviceNub.cpp
//  VoodooI2C
//
//  Created by Alexandre on 07/08/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "../VoodooI2CController/VoodooI2CControllerDriver.hpp"
#include "VoodooI2CDeviceNub.hpp"

#include <Availability.h>

#ifndef __ACIDANTHERA_MAC_SDK
#error "This kext SDK is unsupported. Download from https://github.com/acidanthera/MacKernelSDK"
#endif

#define super IOService
OSDefineMetaClassAndStructors(VoodooI2CDeviceNub, IOService);

// Maximum I2C slave addresses for 7-bit (0x00..0x7F) and 10-bit (0x000..0x3FF) addressing.
// Rejecting higher values keeps address bits out of the upper DW_IC_TAR control bits.
constexpr UInt16 kVoodooI2CMax7BitAddress = 0x7F;
constexpr UInt16 kVoodooI2CMax10BitAddress = 0x3FF;

bool VoodooI2CDeviceNub::attach(IOService* provider, IOService* child) {
    const char *interruptMode = nullptr;

    if (!super::attach(provider))
        return false;

    controller_name = provider->getName();
    setProperty("acpi-device", child);
    acpi_device = OSDynamicCast(IOACPIPlatformDevice, child);

    if (!acpi_device) {
        IOLog("%s::%s Could not get ACPI device\n", controller_name, child->getName());
        return false;
    }

    controller = OSDynamicCast(VoodooI2CControllerDriver, provider);

    if (!controller) {
        IOLog("%s::%s Could not get controller\n", controller_name, child->getName());
        return false;
    }

    if (getDeviceResources() != kIOReturnSuccess) {
        IOLog("%s::%s Could not get device resources\n", controller_name, child->getName());
        return false;
    }

    if (has_gpio_interrupts) {
        gpio_controller = getGPIOController();

        if (!gpio_controller) {
            /* Opt-in polling fallback when firmware describes a GpioInt but no
             * VoodooGPIO service is available. Disabled by default so existing
             * platforms still fail the attach as before.
             */
            if (allowPollingFallback()) {
                has_gpio_interrupts = false;
                gpio_pin = 0;
                gpio_irq = 0;
                setProperty("gpioFallback", "controller-missing");
                IOLog("%s::%s GPIO controller unavailable, falling back to polling\n",
                      controller_name, child->getName());
                setProperty("Interrupt Mode", "Polling");
                setName(child->getName());
                return true;
            }

            IOLog("%s::%s Could not find GPIO controller, exiting\n", controller_name, child->getName());
            return false;
        }

        // Give the GPIO controller some time to load
        IOSleep(500);

        interruptMode = "GPIO";
    } else if (has_apic_interrupts) {
        interruptMode = "APIC";
    } else {
        interruptMode = "Polling";
    }

    setProperty("Interrupt Mode", interruptMode);
    setName(child->getName());

    return true;
}

IOReturn VoodooI2CDeviceNub::callPlatformFunction(const OSSymbol* functionName, bool waitForFunction, void* param1, void* param2, void* param3, void* param4) {
    if (functionName && functionName->isEqualTo(kVoodooI2CTransferKey))
        return transferI2C(static_cast<VoodooI2CTransferRequest*>(param1));

    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOReturn VoodooI2CDeviceNub::disableInterrupt(int source) {
    if (has_gpio_interrupts) {
        return gpio_controller->disableInterrupt(gpio_pin);
    } else {
        return acpi_device->disableInterrupt(source);
    }
}

IOReturn VoodooI2CDeviceNub::enableInterrupt(int source) {
    if (has_gpio_interrupts) {
        return gpio_controller->enableInterrupt(gpio_pin);
    } else {
        return acpi_device->enableInterrupt(source);
    }
}

IOReturn VoodooI2CDeviceNub::evaluateDSM(const char *uuid, UInt32 index, OSObject **result) {
    IOReturn ret;
    uuid_t guid;
    uuid_parse(uuid, guid);

    // convert to mixed-endian
    *(reinterpret_cast<uint32_t *>(guid)) = OSSwapInt32(*(reinterpret_cast<uint32_t *>(guid)));
    *(reinterpret_cast<uint16_t *>(guid) + 2) = OSSwapInt16(*(reinterpret_cast<uint16_t *>(guid) + 2));
    *(reinterpret_cast<uint16_t *>(guid) + 3) = OSSwapInt16(*(reinterpret_cast<uint16_t *>(guid) + 3));

    OSObject *params[] = {
        OSData::withBytes(guid, 16),
        OSNumber::withNumber(I2C_DSM_REVISION, 32),
        OSNumber::withNumber(index, 32),
        OSArray::withCapacity(1),
    };

    ret = acpi_device->evaluateObject("XDSM", result, params, 4);
    if (ret != kIOReturnSuccess) {
        ret = acpi_device->evaluateObject("_DSM", result, params, 4);
    } else {
        IOLog("%s::%s Warning: support for XDSM method is deprecated and will be removed in a future release, please remove related rename.\n", controller_name, getName());
    }

    params[0]->release();
    params[1]->release();
    params[2]->release();
    params[3]->release();
    return ret;
}

IOReturn VoodooI2CDeviceNub::getDeviceResourcesDSM(UInt32 index, OSObject **result) {
    if (evaluateDSM(I2C_DSM_TP7G, DSM_SUPPORT_INDEX, result) != kIOReturnSuccess) {
        IOLog("%s::%s Could not find suitable _DSM or XDSM method\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    OSData *data = OSDynamicCast(OSData, *result);

    if (!data) {
        IOLog("%s::%s Could not get valid return for available TP7G indexes\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    UInt8 availableIndex = *(reinterpret_cast<UInt8 const*>(data->getBytesNoCopy()));
    OSSafeReleaseNULL(data);
    *result = nullptr;

    if (!(availableIndex & (1 << index))) {
        IOLog("%s::%s Returned index 0x%x from _DSM or XDSM method is not supported\n", getName(), acpi_device->getName(), availableIndex);
        return kIOReturnUnsupportedMode;
    }

    return evaluateDSM(I2C_DSM_TP7G, index, result);
}

IOReturn VoodooI2CDeviceNub::parseResourcesCRS(VoodooI2CACPIResourcesParser* res_parser) {
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (acpi_device->evaluateObject("_CRS", &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        IOLog("%s::%s Could not find or evaluate _CRS method\n", getName(), acpi_device->getName());
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    uint8_t const* crs = reinterpret_cast<uint8_t const*>(data->getBytesNoCopy());
    res_parser->parseACPIResources(crs, 0, data->getLength());

    OSSafeReleaseNULL(data);

    IOLog("%s::%s Found valid resources from _CRS method\n", getName(), acpi_device->getName());

    return kIOReturnSuccess;
}

IOReturn VoodooI2CDeviceNub::parseResourcesDSM(VoodooI2CACPIResourcesParser* res_parser) {
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (getDeviceResourcesDSM(TP7G_RESOURCES_INDEX, &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        IOLog("%s::%s Could not retrieve resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    uint8_t const* crs = reinterpret_cast<uint8_t const*>(data->getBytesNoCopy());
    res_parser->parseACPIResources(crs, 0, data->getLength());

    OSSafeReleaseNULL(data);

    IOLog("%s::%s Found valid resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
    return kIOReturnSuccess;
}

IOReturn VoodooI2CDeviceNub::validateAPICInterrupt() {
    OSArray* interrupt_array;
    OSData* interrupt_data;
    const UInt16* interrupt_pin;
    if ((interrupt_array = OSDynamicCast(OSArray, acpi_device->getProperty(gIOInterruptSpecifiersKey))) &&
        (interrupt_data = OSDynamicCast(OSData, interrupt_array->getObject(0))) &&
        (interrupt_pin = reinterpret_cast<const UInt16*>(interrupt_data->getBytesNoCopy(0, 1)))) {
        if (*interrupt_pin <= 0x2f) {
            has_apic_interrupts = true;
            IOLog("%s::%s Found valid APIC interrupt pin (0x%x)\n", getName(), acpi_device->getName(), *interrupt_pin);
            return kIOReturnSuccess;
        }
        IOLog("%s::%s Warning: Incompatible APIC interrupt pin (0x%x > 0x2f)\n", getName(), acpi_device->getName(), *interrupt_pin);
    }
    return kIOReturnUnsupported;
}

IOReturn VoodooI2CDeviceNub::getDeviceResources() {
    VoodooI2CACPIResourcesParser crs_parser, dsm_parser, resource_parser;

    parseResourcesCRS(&crs_parser);
    parseResourcesDSM(&dsm_parser);

    if (!crs_parser.found_i2c && !dsm_parser.found_i2c) {
        IOLog("%s::%s Could not find an I2C Serial Bus declaration\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    bool use_crs_resources = true;

    if (!crs_parser.found_i2c || (dsm_parser.found_i2c && dsm_parser.found_gpio_interrupts)) {
        IOLog("%s::%s Prefer resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
        use_crs_resources = false;
    }

    resource_parser = use_crs_resources ? crs_parser : dsm_parser;

    use_10bit_addressing = resource_parser.i2c_info.address_mode_10Bit;
    setProperty("addrWidth", use_10bit_addressing ? 10 : 7, 8);

    i2c_address = resource_parser.i2c_info.address;
    setProperty("i2cAddress", i2c_address, 16);

    setProperty("sclHz", resource_parser.i2c_info.bus_speed, 32);

    // There is actually no way to avoid APIC interrupt if it is valid
    if (validateAPICInterrupt() == kIOReturnSuccess)
        return kIOReturnSuccess;

    IOPCIDevice *pci_device { nullptr };

    pci_device = controller->nub->controller->physical_device.pci_device;

    bool force_polling = checkKernelArg("-vi2c-force-polling");
    force_polling = force_polling || ((pci_device != nullptr) && (pci_device->getProperty("force-polling") != nullptr));

    if (force_polling) {
        IOLog("%s::%s Forced polling mode, skipping GPIO interrupts\n", getName(), acpi_device->getName());
        return kIOReturnSuccess;
    }

    if (resource_parser.found_gpio_interrupts) {
        IOLog("%s::%s Found valid GPIO interrupts\n", getName(), acpi_device->getName());

        setProperty("gpioPin", resource_parser.gpio_interrupts.pin_number, 16);
        setProperty("gpioIRQ", resource_parser.gpio_interrupts.irq_type, 16);

        has_gpio_interrupts = true;
        gpio_pin = resource_parser.gpio_interrupts.pin_number;
        gpio_irq = resource_parser.gpio_interrupts.irq_type;
    }

    if (!has_apic_interrupts && !has_gpio_interrupts)
        IOLog("%s::%s Warning: Could not find any APIC nor GPIO interrupts. Your chosen satellite will run in polling mode if implemented.\n", getName(), acpi_device->getName());

    return kIOReturnSuccess;
}

bool VoodooI2CDeviceNub::allowPollingFallback() {
    if (checkKernelArg("-vi2c-gpio-fallback-polling"))
        return true;

    if (controller && controller->nub && controller->nub->controller) {
        IOPCIDevice* pci_device = controller->nub->controller->physical_device.pci_device;
        if (pci_device && pci_device->getProperty("gpio-fallback-polling") != nullptr)
            return true;
    }

    return false;
}

VoodooGPIO* VoodooI2CDeviceNub::getGPIOController() {
    VoodooGPIO* gpio_controller = NULL;

    // Wait for GPIO controller, up to 1 second
    OSDictionary* name_match = IOService::serviceMatching("VoodooGPIO");

    IOService* matched = waitForMatchingService(name_match, 1000000000);
    // Avoid referencing the VoodooGPIO::metaClass symbol directly. In a
    // cross-kext dynamic lookup the linker can end up binding it to an
    // invalid address (observed as a page fault on GPI0/INTC1055 systems).
    // metaCast by class name uses the OSMetaClass registry instead.
    if (matched != NULL)
        gpio_controller = static_cast<VoodooGPIO *>(matched->metaCast("VoodooGPIO"));

    if (gpio_controller != NULL) {
        IOLog("%s::%s Got GPIO Controller! %s\n", getName(), acpi_device->getName(), gpio_controller->getName());
    }
    name_match->release();
    OSSafeReleaseNULL(matched);

    return gpio_controller;
}

IOReturn VoodooI2CDeviceNub::getInterruptType(int source, int* interrupt_type) {
    if (has_gpio_interrupts) {
        // IOInterruptEventSource asks for the interrupt type (and decides whether to auto-disable
        // the source) before it calls registerInterrupt(). Set the pin's type from the ACPI
        // resource first, otherwise a level-triggered pin is reported as edge-triggered and
        // interrupt delivery stalls.
        IOReturn ret = gpio_controller->setInterruptTypeForPin(gpio_pin, gpio_irq);
        if (ret != kIOReturnSuccess)
            return ret;
        return gpio_controller->getInterruptType(gpio_pin, interrupt_type);
    } else {
        return acpi_device->getInterruptType(source, interrupt_type);
    }
}

IOWorkLoop* VoodooI2CDeviceNub::getWorkLoop(void) const {
    return work_loop;
}

IOReturn VoodooI2CDeviceNub::readI2C(UInt8* values, UInt16 length) {
    IOReturn ret = command_gate->attemptAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::readI2CGated), values, &length);

    /* attemptAction returns kIOReturnCannotLock when the nub workloop gate is busy.
     * GPIO interrupt delivery runs the HID read from the workloop; fall back to the
     * blocking action only in that case so the interrupt handler actually drains the
     * device instead of leaving a level IRQ asserted.
     */
    if (ret == kIOReturnCannotLock)
        ret = command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::readI2CGated), values, &length);

    return ret;
}

IOReturn VoodooI2CDeviceNub::readI2CGated(UInt8* values, UInt16* length) {
    UInt16 flags = I2C_M_RD;

    if (use_10bit_addressing)
        flags |= I2C_M_TEN;
    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = values,
            .flags = flags,
            .length = *length,
        },
    };

    return controller->transferI2C(msgs, 1);
}

IOReturn VoodooI2CDeviceNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) {
    if (has_gpio_interrupts) {
        IOReturn ret = gpio_controller->setInterruptTypeForPin(gpio_pin, gpio_irq);
        if (ret != kIOReturnSuccess)
            return ret;
        return gpio_controller->registerInterrupt(gpio_pin, target, handler, refcon);
    } else {
        return acpi_device->registerInterrupt(source, target, handler, refcon);
    }
    return kIOReturnSuccess;
}

void VoodooI2CDeviceNub::releaseResources() {
    if (command_gate) {
        command_gate->disable();
        work_loop->removeEventSource(command_gate);
        OSSafeReleaseNULL(command_gate);
    }

    OSSafeReleaseNULL(work_loop);
}

bool VoodooI2CDeviceNub::start(IOService* provider) {
    if (!super::start(provider))
        return false;

    work_loop = IOWorkLoop::workLoop();

    if (!work_loop) {
        IOLog("%s Could not get work loop\n", getName());
        goto exit;
    }

    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate || (work_loop->addEventSource(command_gate) != kIOReturnSuccess)) {
        IOLog("%s Could not open command gate\n", getName());
        goto exit;
    }

    setProperty("IOName", reinterpret_cast<const char*>(OSDynamicCast(OSData, getProperty("name"))->getBytesNoCopy()));

    registerService();

    setProperty("VoodooI2CServices Supported", kOSBooleanTrue);

    return true;
exit:
    releaseResources();
    return false;
}

void VoodooI2CDeviceNub::stop(IOService* provider) {
    releaseResources();
    super::stop(provider);
}

IOReturn VoodooI2CDeviceNub::transferI2C(VoodooI2CTransferRequest* request) {
    if (!ml_get_interrupts_enabled())
        return kIOReturnNotPermitted;

    if (!request)
        return kIOReturnBadArgument;

    if (isInactive() || !command_gate || !controller)
        return kIOReturnNotReady;

    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::transferI2CGated), request);
}

IOReturn VoodooI2CDeviceNub::transferI2CGated(VoodooI2CTransferRequest* request) {
    if (isInactive() || !controller)
        return kIOReturnNotReady;

    if (request->flags & ~kVoodooI2CTransfer10Bit)
        return kIOReturnBadArgument;

    if (request->write_length == 0 && request->read_length == 0)
        return kIOReturnBadArgument;

    UInt16 base_flags = 0;
    UInt16 max_address = kVoodooI2CMax7BitAddress;
    if (request->flags & kVoodooI2CTransfer10Bit) {
        base_flags = I2C_M_TEN;
        max_address = kVoodooI2CMax10BitAddress;
    }

    if (request->address > max_address)
        return kIOReturnBadArgument;

    VoodooI2CControllerBusMessage msgs[2] = {};
    int count = 0;

    if (request->write_length > 0) {
        if (!request->write_buffer)
            return kIOReturnBadArgument;

        msgs[count].address = request->address;
        msgs[count].buffer = const_cast<UInt8*>(request->write_buffer);
        msgs[count].flags = base_flags;
        msgs[count].length = request->write_length;
        count++;
    }

    if (request->read_length > 0) {
        if (!request->read_buffer)
            return kIOReturnBadArgument;

        msgs[count].address = request->address;
        msgs[count].buffer = request->read_buffer;
        msgs[count].flags = base_flags | I2C_M_RD;
        msgs[count].length = request->read_length;
        count++;
    }

    return controller->transferI2C(msgs, count);
}

IOReturn VoodooI2CDeviceNub::unregisterInterrupt(int source) {
    if (has_gpio_interrupts) {
        return gpio_controller->unregisterInterrupt(gpio_pin);
    } else {
        return acpi_device->unregisterInterrupt(source);
    }
}

IOReturn VoodooI2CDeviceNub::writeI2C(UInt8 *values, UInt16 length) {
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::writeI2CGated), values, &length);
}

IOReturn VoodooI2CDeviceNub::writeI2CGated(UInt8* values, UInt16* length) {
    UInt16 flags = 0;
    if (use_10bit_addressing)
        flags = I2C_M_TEN;

    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = values,
            .flags = flags,
            .length = *length,
        },
    };
    return controller->transferI2C(msgs, 1);
}

IOReturn VoodooI2CDeviceNub::writeReadI2C(UInt8 *write_buffer, UInt16 write_length, UInt8 *read_buffer, UInt16 read_length) {
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::writeReadI2CGated), write_buffer, &write_length, read_buffer, &read_length);
}
IOReturn VoodooI2CDeviceNub::writeReadI2CGated(UInt8* write_buffer, UInt16* write_length, UInt8* read_buffer, UInt16* read_length) {
    UInt16 read_flags = I2C_M_RD;
    if (use_10bit_addressing)
        read_flags |= I2C_M_TEN;

    UInt16 write_flags = 0;

    if (use_10bit_addressing)
        write_flags = I2C_M_TEN;
    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = write_buffer,
            .flags = write_flags,
            .length = *write_length,
        },
        {
            .address = i2c_address,
            .buffer = read_buffer,
            .flags = read_flags,
            .length = *read_length,
        }
    };
    return controller->transferI2C(msgs, 2);
}
