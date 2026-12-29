// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0

#import <XCTest/XCTest.h>

int runMemoryDiskTests(const char *propertyList);

@interface PitayaMemoryDiskTests : XCTestCase
@end

@implementation PitayaMemoryDiskTests

/// The driver's own source, built against a stand-in for the parts of IOKit that it uses. The log names the test that failed
- (void)testDriver
{
    NSString *root = [[@__FILE__ stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    XCTAssertEqual(runMemoryDiskTests([root stringByAppendingPathComponent:@"PitayaMemoryDisk/Info.plist"].fileSystemRepresentation), 0);
}

@end
