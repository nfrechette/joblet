////////////////////////////////////////////////////////////////////////////////
// The MIT License (MIT)
//
// Copyright (c) 2026 Nicholas Frechette & Joblet contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
////////////////////////////////////////////////////////////////////////////////

#import <UIKit/UIKit.h>

#include "benchmark.impl.h"

#include <mach/mach_time.h>
#include <sys/sysctl.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

// Return the instruction set level for the JSON context read by bench/report.py and bench/regen.py.
// iOS supports arm64 only, so this function matches main_generic and returns "n/a". Read compiler
// macros so a wrong target fails the build here.
static const char* get_isa_level()
{
#if defined(__aarch64__)
	return "n/a";
#else
	#error "joblet_bench on iOS is arm64 only"
#endif
}

// Return one sysctl string, or an empty string if the query fails.
static std::string get_sysctl_string(const char* name)
{
	char value[256] = {};
	size_t value_size = sizeof(value) - 1;
	if (sysctlbyname(name, value, &value_size, nullptr, 0) != 0)
		return std::string();
	return std::string(value);
}

static std::string get_cache_line_size()
{
	int64_t line_size = 0;
	size_t line_size_size = sizeof(line_size);
	if (sysctlbyname("hw.cachelinesize", &line_size, &line_size_size, nullptr, 0) != 0)
		return std::string();
	return std::to_string(line_size);
}

// Count how many times the app leaves the foreground during a run. iOS suspends background apps
// while timed windows continue to elapse.
static std::atomic<uint32_t> g_num_deactivations{ 0 };

static double mach_ticks_to_seconds(uint64_t ticks)
{
	mach_timebase_info_data_t timebase;
	mach_timebase_info(&timebase);
	return double(ticks) * double(timebase.numer) / double(timebase.denom) * 1.0e-9;
}

// Run benchmarks on a worker thread because iOS terminates apps that block the main run loop.
static void run_benchmarks(std::vector<std::string> arguments)
{
	// devicectl cannot specify a path inside the app container, so write the report to Documents
	// unless the caller passes --benchmark_out. make.py and bench/device.py copy it from there.
	bool has_output = false;
	for (const std::string& argument : arguments)
		has_output |= argument.rfind("--benchmark_out=", 0) == 0;

	NSString* documents = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
	NSString* guard = [documents stringByAppendingPathComponent:@"joblet_run_guard.json"];

	// Remove stale files so a failed run does not look like valid output.
	[[NSFileManager defaultManager] removeItemAtPath:guard error:nil];

	if (!has_output)
	{
		NSString* report = [documents stringByAppendingPathComponent:@"benchmark_results.json"];
		[[NSFileManager defaultManager] removeItemAtPath:report error:nil];

		arguments.push_back(std::string("--benchmark_out=") + report.UTF8String);
		arguments.push_back("--benchmark_out_format=json");
	}

	std::vector<char*> argv;
	for (std::string& argument : arguments)
		argv.push_back(argument.data());
	argv.push_back(nullptr);

	int argc = int(argv.size()) - 1;
	benchmark::Initialize(&argc, argv.data());
	benchmark::AddCustomContext("joblet_isa", get_isa_level());

	// Record device metadata that the host cannot query, so bench/report.py can print it above tables.
	benchmark::AddCustomContext("joblet_machine", get_sysctl_string("hw.machine"));
	benchmark::AddCustomContext("joblet_cache_line", get_cache_line_size());

	// Measure device sleep time for bench/device.py. mach_continuous_time advances during sleep,
	// whereas mach_absolute_time stops. A sleep does not fail a timed window, but it makes the window
	// report almost no work. See bench/sleep_guard.py.
	g_num_deactivations = 0;
	const uint64_t absolute_start = mach_absolute_time();
	const uint64_t continuous_start = mach_continuous_time();

	benchmark::RunSpecifiedBenchmarks();

	const uint64_t absolute_ticks = mach_absolute_time() - absolute_start;
	const uint64_t continuous_ticks = mach_continuous_time() - continuous_start;
	// Use a signed difference and clamp at zero because sequential clock reads can make continuous_ticks
	// slightly smaller than absolute_ticks during an awake run.
	const int64_t slept_ticks = int64_t(continuous_ticks) - int64_t(absolute_ticks);
	const double slept_seconds = slept_ticks > 0 ? mach_ticks_to_seconds(uint64_t(slept_ticks)) : 0.0;

	NSString* guard_json = [NSString stringWithFormat:@"{\"slept_seconds\": %.3f, \"deactivations\": %u}\n",
		slept_seconds, g_num_deactivations.load()];
	[guard_json writeToFile:guard atomically:YES encoding:NSUTF8StringEncoding error:nil];

	std::fflush(stdout);
	std::fflush(stderr);

	// Exit explicitly when the run finishes so devicectl --console returns and make.py detects completion.
	dispatch_async(dispatch_get_main_queue(), ^{ std::exit(0); });
}

@interface joblet_bench_scene_delegate : UIResponder <UIWindowSceneDelegate>
@property (strong, nonatomic) UIWindow* window;
@end

@implementation joblet_bench_scene_delegate

- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)connectionOptions
{
	(void)session;
	(void)connectionOptions;

	UILabel* label = [[UILabel alloc] init];
	label.text = @"joblet_bench is running.\nKeep the app in front until it exits.";
	label.numberOfLines = 0;
	label.textAlignment = NSTextAlignmentCenter;

	UIViewController* controller = [[UIViewController alloc] init];
	controller.view.backgroundColor = UIColor.systemBackgroundColor;
	label.frame = controller.view.bounds;
	label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[controller.view addSubview:label];

	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
	self.window.rootViewController = controller;
	[self.window makeKeyAndVisible];
}

- (void)sceneWillResignActive:(UIScene*)scene
{
	(void)scene;
	g_num_deactivations++;
}

@end

@interface joblet_bench_app_delegate : UIResponder <UIApplicationDelegate>
@end

@implementation joblet_bench_app_delegate

- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)launchOptions
{
	(void)launchOptions;

	// Keep the screen awake so iOS does not lock the device and suspend the app during a run.
	application.idleTimerDisabled = YES;

	std::vector<std::string> arguments;
	for (NSString* argument in NSProcessInfo.processInfo.arguments)
		arguments.emplace_back(argument.UTF8String);

	// Assign the benchmark control thread the same QoS class as the workers because it starts and
	// stops each timed window.
	std::thread([arguments]()
	{
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		run_benchmarks(arguments);
	}).detach();

	return YES;
}

@end

int main(int argc, char* argv[])
{
	@autoreleasepool
	{
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([joblet_bench_app_delegate class]));
	}
}
