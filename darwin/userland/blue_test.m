/*
 * blue_test: Bluetooth Low Energy as an application reaches it, through CoreBluetooth -- for bt=2 (the kernel's WCN6750,
 * bsd/dev/hakios_bt*.c, and its bridge to bluetoothd):
 *   blue_test adv [SECONDS]               advertise (CBPeripheralManager) the name "HakiOS" and a service 0xFFF0 for
 *                                         SECONDS (20); a phone's scanner (nRF Connect and the like) should see it
 *   blue_test scan [SECONDS]              the LE devices heard (CBCentralManager) in SECONDS (10): identifier, name, the
 *                                         strongest signal, how many advertisements
 *   blue_test connect UUID [SECONDS]      connect to the device of that identifier (from scan) and list its services and
 *                                         their characteristics, SECONDS (20) at most
 * One line per event; the exit status 0 when what was asked for happened (advertising started, a device heard, the
 * services read).
 */
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>

static int status = 1;

static const char *
state_name(NSInteger state)
{
	switch (state) {
	case CBManagerStatePoweredOn: return "on";
	case CBManagerStatePoweredOff: return "off";
	case CBManagerStateUnauthorized: return "not allowed";
	case CBManagerStateUnsupported: return "not supported";
	case CBManagerStateResetting: return "resetting";
	default: return "unknown";
	}
}

@interface Advertiser : NSObject <CBPeripheralManagerDelegate>
@end

@implementation Advertiser
- (void)peripheralManagerDidUpdateState:(CBPeripheralManager *)manager
{
	printf("blue_test: Bluetooth %s\n", state_name(manager.state));
	if (manager.state == CBManagerStatePoweredOn && !manager.isAdvertising) {
		[manager startAdvertising:@{ CBAdvertisementDataLocalNameKey: @"HakiOS",
		    CBAdvertisementDataServiceUUIDsKey: @[ [CBUUID UUIDWithString:@"FFF0"] ] }];
	}
}

- (void)peripheralManagerDidStartAdvertising:(CBPeripheralManager *)manager error:(NSError *)error
{
	if (error != nil) {
		printf("blue_test: advertising refused: %s\n", error.description.UTF8String);
		exit(1);
	}
	printf("blue_test: advertising as \"HakiOS\" (service FFF0)\n");
	fflush(stdout);
	status = 0;
}
@end

@interface Scanner : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
@property (strong) NSMutableDictionary<NSUUID *, NSMutableDictionary *> *heard;
@property (strong) NSUUID *wanted;
@property (strong) CBPeripheral *peripheral;
@property NSInteger characteristicsAsked;
@end

@implementation Scanner
- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
	printf("blue_test: Bluetooth %s\n", state_name(central.state));
	if (central.state != CBManagerStatePoweredOn) {
		return;
	}
	if (self.wanted != nil) {
		NSArray<CBPeripheral *> *known = [central retrievePeripheralsWithIdentifiers:@[ self.wanted ]];

		if (known.count != 0) {
			self.peripheral = known[0];
			self.peripheral.delegate = self;
			printf("blue_test: connecting to %s\n", self.wanted.UUIDString.UTF8String);
			[central connectPeripheral:self.peripheral options:nil];
			return;
		}
		printf("blue_test: %s not known yet: scanning for it\n", self.wanted.UUIDString.UTF8String);
	}
	[central scanForPeripheralsWithServices:nil options:@{ CBCentralManagerScanOptionAllowDuplicatesKey: @YES }];
}

- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
    advertisementData:(NSDictionary<NSString *, id> *)data RSSI:(NSNumber *)rssi
{
	NSMutableDictionary *seen = self.heard[peripheral.identifier];
	NSString *name = data[CBAdvertisementDataLocalNameKey] ?: peripheral.name;

	if (seen == nil) {
		seen = [@{ @"rssi": rssi, @"count": @0 } mutableCopy];
		self.heard[peripheral.identifier] = seen;
	}
	if (name != nil) {
		seen[@"name"] = name;
	}
	if (rssi.intValue < 0 && rssi.intValue > [seen[@"rssi"] intValue]) {
		seen[@"rssi"] = rssi;
	}
	seen[@"count"] = @([seen[@"count"] intValue] + 1);
	if (self.wanted != nil && [peripheral.identifier isEqual:self.wanted] && self.peripheral == nil) {
		[central stopScan];
		self.peripheral = peripheral;
		peripheral.delegate = self;
		printf("blue_test: heard %s: connecting\n", self.wanted.UUIDString.UTF8String);
		[central connectPeripheral:peripheral options:nil];
	}
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral
{
	printf("blue_test: connected to %s (%s)\n", peripheral.identifier.UUIDString.UTF8String,
	    peripheral.name.UTF8String ?: "no name");
	fflush(stdout);
	[peripheral discoverServices:nil];
}

- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error
{
	printf("blue_test: not connected: %s\n", error.description.UTF8String);
	exit(1);
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error
{
	printf("blue_test: disconnected%s%s\n", error != nil ? ": " : "", error != nil ? error.description.UTF8String : "");
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error
{
	if (error != nil) {
		printf("blue_test: services not read: %s\n", error.description.UTF8String);
		exit(1);
	}
	printf("blue_test: %lu services\n", (unsigned long)peripheral.services.count);
	for (CBService *service in peripheral.services) {
		self.characteristicsAsked++;
		[peripheral discoverCharacteristics:nil forService:service];
	}
	if (peripheral.services.count == 0) {
		status = 0;
		exit(0);
	}
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error
{
	printf("blue_test: service %s: %lu characteristics%s\n", service.UUID.UUIDString.UTF8String,
	    (unsigned long)service.characteristics.count, error != nil ? " (an error)" : "");
	for (CBCharacteristic *c in service.characteristics) {
		printf("blue_test:   %s properties %#lx\n", c.UUID.UUIDString.UTF8String, (unsigned long)c.properties);
	}
	if (--self.characteristicsAsked == 0) {
		status = 0;
		fflush(stdout);
		exit(0);
	}
}
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		const char *what = argc > 1 ? argv[1] : "";
		dispatch_queue_t queue = dispatch_queue_create("blue_test", DISPATCH_QUEUE_SERIAL);
		int seconds;
		id keep = nil, manager = nil;

		setvbuf(stdout, NULL, _IOLBF, 0);
		if (strcmp(what, "adv") == 0) {
			seconds = argc > 2 ? atoi(argv[2]) : 20;
			keep = [Advertiser new];
			manager = [[CBPeripheralManager alloc] initWithDelegate:keep queue:queue];
		} else if (strcmp(what, "scan") == 0 || (strcmp(what, "connect") == 0 && argc > 2)) {
			Scanner *scanner = [Scanner new];

			scanner.heard = [NSMutableDictionary new];
			if (what[0] == 'c') {
				scanner.wanted = [[NSUUID alloc] initWithUUIDString:@(argv[2])];
				if (scanner.wanted == nil) {
					fprintf(stderr, "blue_test: %s is not an identifier\n", argv[2]);
					return 2;
				}
			}
			seconds = argc > (what[0] == 'c' ? 3 : 2) ? atoi(argv[what[0] == 'c' ? 3 : 2]) : (what[0] == 'c' ? 20 : 10);
			keep = scanner;
			manager = [[CBCentralManager alloc] initWithDelegate:scanner queue:queue];
		} else {
			fprintf(stderr, "usage: blue_test adv [SECONDS] | scan [SECONDS] | connect UUID [SECONDS]\n");
			return 2;
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC), queue, ^{
			if ([keep isKindOfClass:[Scanner class]]) {
				Scanner *scanner = keep;

				if (scanner.wanted != nil) {
					printf("blue_test: %s: nothing in %d s\n", scanner.wanted.UUIDString.UTF8String, seconds);
					exit(1);
				}
				[(CBCentralManager *)manager stopScan];
				printf("blue_test: %lu devices heard in %d s\n", (unsigned long)scanner.heard.count, seconds);
				for (NSUUID *uuid in scanner.heard) {
					NSDictionary *seen = scanner.heard[uuid];

					printf("blue_test:   %s %4d dBm %5d advertisements  %s\n", uuid.UUIDString.UTF8String,
					    [seen[@"rssi"] intValue], [seen[@"count"] intValue], [seen[@"name"] UTF8String] ?: "");
				}
				exit(scanner.heard.count != 0 ? 0 : 1);
			}
			[(CBPeripheralManager *)manager stopAdvertising];
			printf("blue_test: advertising stopped after %d s\n", seconds);
			exit(status);
		});
		dispatch_main();
	}
}
