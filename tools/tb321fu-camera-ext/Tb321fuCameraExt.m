// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / Titan 880) CoreMediaIO Camera Extension Scaffold.
//
// Architectural companion to package/Tb321fuCamProbe.cpp and package/Tb321fuIspCore.h.
// Intentionally NOT auto-installed until hardware CAMSS TZ/MMIO probe (`cam-probe=1`)
// confirms non-collapsed Titan 880 MMIO accessibility on TB321FU macOS 27.3.
#import <Foundation/Foundation.h>
#import <CoreMediaIO/CoreMediaIO.h>

@interface Tb321fuCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property (strong) CMIOExtensionProvider *provider;
@end

@implementation Tb321fuCameraProviderSource

- (instancetype)init {
    self = [super init];
    if (self) {
        _provider = [[CMIOExtensionProvider alloc] initWithSource:self clientQueue:nil];
    }
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable * _Nullable)outError {
    (void)client;
    (void)outError;
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
    (void)client;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer, nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError * _Nullable * _Nullable)outError {
    (void)outError;
    CMIOExtensionProviderProperties *props = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        props.manufacturer = @"TB321FU Open Port";
    }
    return props;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties
                        error:(NSError * _Nullable * _Nullable)outError {
    (void)providerProperties;
    (void)outError;
    return YES;
}

@end

static Tb321fuCameraProviderSource *gProviderSource = nil;

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        // CMIOExtensionProvider.source is weak; retain strongly in global so ARC never frees it.
        gProviderSource = [[Tb321fuCameraProviderSource alloc] init];
        [CMIOExtensionProvider startServiceWithProvider:gProviderSource.provider];
        CFRunLoopRun();
    }
    return 0;
}
