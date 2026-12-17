import argparse
import json
import multiprocessing
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys

def get_android_ndk_dir():
	for env_var in ['ANDROID_NDK_HOME', 'ANDROID_NDK_ROOT']:
		ndk_dir = os.environ.get(env_var)
		if ndk_dir and os.path.isdir(ndk_dir):
			return ndk_dir

	# The SDK manager installs each NDK version under <sdk>/ndk/<version>, we use the most recent one
	for env_var in ['ANDROID_HOME', 'ANDROID_SDK_ROOT']:
		sdk_dir = os.environ.get(env_var)
		if not sdk_dir:
			continue

		ndk_root_dir = os.path.join(sdk_dir, 'ndk')
		if not os.path.isdir(ndk_root_dir):
			continue

		ndk_versions = [entry for entry in os.listdir(ndk_root_dir) if re.match(r'^\d+(\.\d+)*$', entry)]
		if ndk_versions:
			ndk_version = max(ndk_versions, key=lambda version: [int(part) for part in version.split('.')])
			return os.path.join(ndk_root_dir, ndk_version)

	# Homebrew's cask installs one NDK at a fixed path and sets no variable
	for ndk_dir in ['/opt/homebrew/share/android-ndk', '/usr/local/share/android-ndk']:
		if os.path.isdir(ndk_dir):
			return ndk_dir

	return None

def parse_argv():
	parser = argparse.ArgumentParser(add_help=False)

	actions = parser.add_argument_group(title='Actions', description='If no action is specified, on Windows, OS X, and Linux the solution/make files are generated.  Multiple actions can be used simultaneously.')
	actions.add_argument('-build', action='store_true')
	actions.add_argument('-clean', action='store_true')
	actions.add_argument('-clean_only', action='store_true')
	actions.add_argument('-unit_test', action='store_true')
	actions.add_argument('-bench', action='store_true', help='Build the benchmark executable')
	actions.add_argument('-run_bench', action='store_true', help='Run the benchmark executable, requires -bench')
	actions.add_argument('-compare_wc', action='store_true', help='Add the Work Contracts head to head to the benchmarks, requires -bench and its submodules')
	actions.add_argument('-compare_tbb', action='store_true', help='Add the oneTBB head to head to the benchmarks, requires -bench and its submodule')
	actions.add_argument('-counters', action='store_true', help='Add the raw CPU counter benchmarks, requires -bench. Apple silicon, where running them needs root, and Android, where it does not')
	actions.add_argument('-cascade_stats', action='store_true', help='Count how far the work mask publishes and clears walk. Diagnostic: it perturbs the timings, so read the counts and take the times from an ordinary build')
	actions.add_argument('-eviction_stats', action='store_true', help='Count how many adds evict rather than spill. Diagnostic: it puts an atomic on the eviction path, so take the times of the full tree rows from an ordinary build')

	target = parser.add_argument_group(title='Target')
	target.add_argument('-compiler', choices=['vs2015', 'vs2017', 'vs2019', 'vs2019-clang', 'vs2022', 'vs2022-clang', 'vs2026', 'vs2026-clang', 'android', 'clang', 'clang4', 'clang5', 'clang6', 'clang7', 'clang8', 'clang9', 'clang10', 'clang11', 'clang12', 'clang13', 'clang14', 'clang15', 'clang16', 'clang17', 'clang18', 'clang19', 'clang20', 'clang21', 'clang22', 'clang23', 'gcc', 'gcc5', 'gcc6', 'gcc7', 'gcc8', 'gcc9', 'gcc10', 'gcc11', 'gcc12', 'gcc13', 'gcc14', 'gcc15', 'osx', 'ios', 'emscripten'], help='Defaults to the host system\'s default compiler')
	target.add_argument('-config', choices=['Debug', 'Release'], type=str.capitalize)
	target.add_argument('-cpu', choices=['x86', 'x64', 'armv7', 'arm64', 'arm64ec', 'wasm'], help='Defaults to the host system\'s architecture')
	target.add_argument('-cpp_version', choices=['20'], help='Defaults to C++20')
	target.add_argument('-android_arch', choices=['armv8-a', 'armv8.2-a+rcpc', 'armv9.2-a'], help='The arm64 target that every target of an Android build compiles for. armv8-a is the NDK default and runs on every arm64 core, the other two add inline LSE atomics and RCpc and refuse to run on an ARMv8.0 core. It reaches the comparison arms as well. Defaults to armv8-a')
	target.add_argument('-isa', choices=['baseline', 'v2', 'v3'], help='The x86-64 instruction set level to build every target at. baseline has no POPCNT, v2 adds it, v3 adds BMI1 and BMI2. x64 only, and it reaches the comparison arms as well. Defaults to baseline')
	target.add_argument('-sanitizer', choices=['none', 'tsan', 'asan', 'ubsan'], help='Enable a runtime sanitizer for every target: tsan, asan, or ubsan. Defaults to none')

	misc = parser.add_argument_group(title='Miscellaneous')
	misc.add_argument('-num_threads', help='No. to use while compiling and regressing')
	misc.add_argument('-tests_matching', help='Only run tests whose names match this regex')
	misc.add_argument('-bench_filter', help='Only run benchmarks whose names match this regex, requires -run_bench. Prefixing it with - runs everything that does not match instead, which needs the -bench_filter=<regex> spelling since a separate argument starting with a dash reads as an option')
	misc.add_argument('-ci', action='store_true', help='Whether or not this is a Continuous Integration build')
	misc.add_argument('-ios_team', help='The Apple development team ID that signs the iOS benchmark app, required for -compiler ios -bench outside of CI')
	misc.add_argument('-ios_bundle_id', help='The bundle identifier of the iOS benchmark app. Defaults to com.joblet.bench')
	misc.add_argument('-ios_device', help='The device that -run_bench installs and runs the iOS benchmark app on, by name or UDID. Defaults to the one connected device')
	misc.add_argument('-help', action='help', help='Display this usage information')

	num_threads = multiprocessing.cpu_count()
	if platform.system() == 'Linux' and sys.version_info >= (3, 4):
		num_threads = len(os.sched_getaffinity(0))
	if not num_threads or num_threads == 0:
		num_threads = 4

	parser.set_defaults(build=False, clean=False, clean_only=False, unit_test=False,
		compiler=None, config='Release', cpu=None, cpp_version='20', isa='baseline', android_arch='armv8-a', sanitizer='none', num_threads=num_threads, tests_matching='', vector_mix_test=False,
		bench=False, run_bench=False, compare_wc=False, compare_tbb=False, counters=False, cascade_stats=False, eviction_stats=False, bench_filter='',
		ios_team=None, ios_bundle_id='com.joblet.bench', ios_device=None)

	args = parser.parse_args()

	is_arm64_cpu = False
	if platform.machine() == 'arm64' or platform.machine() == 'aarch64':
		is_arm64_cpu = True

	# Sanitize and validate our options
	if args.compiler == 'android':
		if not args.cpu:
			args.cpu = 'arm64'

		if not platform.system() in ['Windows', 'Darwin', 'Linux']:
			print('Android is only supported on Windows, OS X, and Linux')
			sys.exit(1)

		if not args.cpu in ['armv7', 'arm64']:
			print('{} cpu architecture not in supported list [armv7, arm64] for Android'.format(args.cpu))
			sys.exit(1)

		if not platform.system() == 'Windows':
			# On OS X and Linux, the NDK's CMake toolchain builds the generic executables and adb runs them
			if not get_android_ndk_dir():
				print('Failed to find the Android NDK, set ANDROID_NDK_HOME to its directory')
				sys.exit(1)

			# The tests run as executables on the device and not through ctest, so no test name is known here
			if args.tests_matching:
				print('-tests_matching is not supported on Android, run one executable by hand with adb')
				sys.exit(1)

	elif args.compiler == 'ios':
		if not args.cpu:
			args.cpu = 'arm64'

		if not platform.system() == 'Darwin':
			print('iOS is only supported on OS X')
			sys.exit(1)

		if args.unit_test:
			print('Unit tests cannot run from the command line on iOS')
			sys.exit(1)

		if not args.cpu in ['arm64']:
			print('{} cpu architecture not in supported list [arm64] for iOS'.format(args.cpu))
			sys.exit(1)

		# kperf needs root, which an app on a device never has
		if args.counters:
			print('-counters does not build for iOS')
			sys.exit(1)

		# An app has to be signed to install on a device, and only a team can sign it
		if args.bench and not args.ci and not args.ios_team:
			print('-compiler ios -bench needs -ios_team <team ID> to sign the app, see: security find-identity -v -p codesigning')
			sys.exit(1)
	elif args.compiler == 'emscripten':
		if not args.cpu:
			args.cpu = 'wasm'

		if not platform.system() == 'Darwin' and not platform.system() == 'Linux':
			print('Emscripten is only supported on OS X and Linux')
			sys.exit(1)

		if not args.cpu in ['wasm']:
			print('{} cpu architecture not in supported list [wasm] for Emscripten'.format(args.cpu))
			sys.exit(1)
	else:
		if not args.cpu:
			if is_arm64_cpu:
				args.cpu = 'arm64'
			else:
				args.cpu = 'x64'

	if args.cpu == 'arm64':
		is_arm_supported = False

		# Cross compilation
		if args.compiler in ['vs2017', 'vs2019', 'vs2022', 'vs2026', 'ios', 'android']:
			is_arm_supported = True

		# Native compilation
		if platform.system() == 'Darwin' and is_arm64_cpu:
			is_arm_supported = True
		elif platform.system() == 'Linux' and is_arm64_cpu:
			is_arm_supported = True

		if not is_arm_supported:
			print('arm64 is only supported with VS2017, VS2019, VS2022, OS X (M* processors), Linux, Android, and iOS')
			sys.exit(1)
	elif args.cpu == 'arm64ec':
		if not args.compiler in ['vs2019', 'vs2022', 'vs2026']:
			print('arm64ec is only supported with VS2019, VS2022 and VS2026')
			sys.exit(1)
	elif args.cpu == 'armv7':
		if not args.compiler == 'android':
			print('armv7 is only supported with Android')
			sys.exit(1)
	elif args.cpu == 'wasm':
		if not args.compiler == 'emscripten':
			print('wasm is only supported with Emscripten')
			sys.exit(1)

	# The -march names the level maps to are x86-64 only. One test covers every target that is not,
	# which is why the three per platform AVX refusals this replaced are gone
	if args.android_arch != 'armv8-a' and (args.compiler != 'android' or args.cpu != 'arm64'):
		print('-android_arch {} is for -compiler android on arm64 only'.format(args.android_arch))
		sys.exit(1)

	if args.isa != 'baseline' and args.cpu != 'x64':
		print('-isa {} is x64 only, and this build is {}'.format(args.isa, args.cpu))
		sys.exit(1)

	if args.sanitizer != 'none':
		if args.compiler in ['android', 'ios', 'emscripten']:
			print('-sanitizer {} is not supported for {}'.format(args.sanitizer, args.compiler))
			sys.exit(1)

		if platform.system() == 'Windows':
			if args.sanitizer == 'tsan':
				print('-sanitizer tsan is not supported on Windows')
				sys.exit(1)
			if args.sanitizer == 'ubsan' and (not args.compiler or not args.compiler.endswith('-clang')):
				print('-sanitizer ubsan is not supported with MSVC')
				sys.exit(1)

	if platform.system() == 'Darwin' and args.cpu == 'x86':
		result = subprocess.check_output(['xcodebuild', '-version']).decode("utf-8")
		if 'Xcode 11' in result:
			print('Versions of Xcode 11 and up no longer support x86')
			sys.exit(1)

	return args

def get_generator(compiler, cpu):
	if compiler == None:
		return None

	if platform.system() == 'Windows':
		if compiler == 'vs2015':
			if cpu == 'x86':
				return 'Visual Studio 14'
			elif cpu == 'x64':
				return 'Visual Studio 14 Win64'
		elif compiler == 'vs2017':
			if cpu == 'x86':
				return 'Visual Studio 15'
			elif cpu == 'x64':
				return 'Visual Studio 15 Win64'
			elif cpu == 'arm64':
				# VS2017 ARM/ARM64 support only works with cmake 3.13 and up and the architecture must be specified with
				# the -A cmake switch
				return 'Visual Studio 15 2017'
		elif compiler == 'vs2019' or compiler == 'vs2019-clang':
			return 'Visual Studio 16 2019'
		elif compiler == 'vs2022' or compiler == 'vs2022-clang':
			return 'Visual Studio 17 2022'
		elif compiler == 'vs2026' or compiler == 'vs2026-clang':
			return 'Visual Studio 18 2026'
		elif compiler == 'android':
			# For Android, we use the default generator since we don't build with CMake
			return None
	elif platform.system() == 'Darwin':
		if compiler == 'osx' or compiler == 'ios':
			return 'Xcode'
		elif compiler == 'emscripten' or compiler == 'android':
			# Emscripten and the Android NDK use the default generator
			return None
	elif platform.system() == 'Linux':
		if compiler == 'emscripten' or compiler == 'android':
			# Emscripten and the Android NDK use the default generator
			return None

		return 'Unix Makefiles'

	print('Unknown compiler: {}'.format(compiler))
	print('See help with: python make.py -help')
	sys.exit(1)

def get_architecture(compiler, cpu):
	if compiler == None:
		return None

	if platform.system() == 'Windows':
		if compiler == 'vs2017':
			if cpu == 'arm64':
				return 'ARM64'

		is_modern_vs = False
		if compiler == 'vs2019' or compiler == 'vs2019-clang':
			is_modern_vs = True
		elif compiler == 'vs2022' or compiler == 'vs2022-clang':
			is_modern_vs = True
		elif compiler == 'vs2026' or compiler == 'vs2026-clang':
			is_modern_vs = True

		if is_modern_vs:
			if cpu == 'x86':
				return 'Win32'
			else:
				return cpu

	# This compiler/cpu pair does not need the architecture switch
	return None

def get_toolchain(compiler, cmake_script_dir):
	if platform.system() == 'Windows' and compiler == 'android':
		return os.path.join(cmake_script_dir, 'Toolchain-Android.cmake')
	elif compiler == 'android':
		return os.path.join(get_android_ndk_dir(), 'build', 'cmake', 'android.toolchain.cmake')
	elif platform.system() == 'Darwin' and compiler == 'ios':
		return os.path.join(cmake_script_dir, 'Toolchain-iOS.cmake')

	# No toolchain
	return None

def set_compiler_env(compiler, args):
	if platform.system() == 'Linux':
		if compiler == 'clang':
			os.environ['CC'] = 'clang'
			os.environ['CXX'] = 'clang++'
		elif compiler == 'clang4':
			os.environ['CC'] = 'clang-4.0'
			os.environ['CXX'] = 'clang++-4.0'
		elif compiler == 'clang5':
			os.environ['CC'] = 'clang-5.0'
			os.environ['CXX'] = 'clang++-5.0'
		elif compiler == 'clang6':
			os.environ['CC'] = 'clang-6.0'
			os.environ['CXX'] = 'clang++-6.0'
		elif compiler == 'clang7':
			os.environ['CC'] = 'clang-7'
			os.environ['CXX'] = 'clang++-7'
		elif compiler == 'clang8':
			os.environ['CC'] = 'clang-8'
			os.environ['CXX'] = 'clang++-8'
		elif compiler == 'clang9':
			os.environ['CC'] = 'clang-9'
			os.environ['CXX'] = 'clang++-9'
		elif compiler == 'clang10':
			os.environ['CC'] = 'clang-10'
			os.environ['CXX'] = 'clang++-10'
		elif compiler == 'clang11':
			os.environ['CC'] = 'clang-11'
			os.environ['CXX'] = 'clang++-11'
		elif compiler == 'clang12':
			os.environ['CC'] = 'clang-12'
			os.environ['CXX'] = 'clang++-12'
		elif compiler == 'clang13':
			os.environ['CC'] = 'clang-13'
			os.environ['CXX'] = 'clang++-13'
		elif compiler == 'clang14':
			os.environ['CC'] = 'clang-14'
			os.environ['CXX'] = 'clang++-14'
		elif compiler == 'clang15':
			os.environ['CC'] = 'clang-15'
			os.environ['CXX'] = 'clang++-15'
		elif compiler == 'clang16':
			os.environ['CC'] = 'clang-16'
			os.environ['CXX'] = 'clang++-16'
		elif compiler == 'clang17':
			os.environ['CC'] = 'clang-17'
			os.environ['CXX'] = 'clang++-17'
		elif compiler == 'clang18':
			os.environ['CC'] = 'clang-18'
			os.environ['CXX'] = 'clang++-18'
		elif compiler == 'clang19':
			os.environ['CC'] = 'clang-19'
			os.environ['CXX'] = 'clang++-19'
		elif compiler == 'clang20':
			os.environ['CC'] = 'clang-20'
			os.environ['CXX'] = 'clang++-20'
		elif compiler == 'clang21':
			os.environ['CC'] = 'clang-21'
			os.environ['CXX'] = 'clang++-21'
		elif compiler == 'clang22':
			os.environ['CC'] = 'clang-22'
			os.environ['CXX'] = 'clang++-22'
		elif compiler == 'clang23':
			os.environ['CC'] = 'clang-23'
			os.environ['CXX'] = 'clang++-23'
		elif compiler == 'gcc':
			os.environ['CC'] = 'gcc'
			os.environ['CXX'] = 'g++'
		elif compiler == 'gcc5':
			os.environ['CC'] = 'gcc-5'
			os.environ['CXX'] = 'g++-5'
		elif compiler == 'gcc6':
			os.environ['CC'] = 'gcc-6'
			os.environ['CXX'] = 'g++-6'
		elif compiler == 'gcc7':
			os.environ['CC'] = 'gcc-7'
			os.environ['CXX'] = 'g++-7'
		elif compiler == 'gcc8':
			os.environ['CC'] = 'gcc-8'
			os.environ['CXX'] = 'g++-8'
		elif compiler == 'gcc9':
			os.environ['CC'] = 'gcc-9'
			os.environ['CXX'] = 'g++-9'
		elif compiler == 'gcc10':
			os.environ['CC'] = 'gcc-10'
			os.environ['CXX'] = 'g++-10'
		elif compiler == 'gcc11':
			os.environ['CC'] = 'gcc-11'
			os.environ['CXX'] = 'g++-11'
		elif compiler == 'gcc12':
			os.environ['CC'] = 'gcc-12'
			os.environ['CXX'] = 'g++-12'
		elif compiler == 'gcc13':
			os.environ['CC'] = 'gcc-13'
			os.environ['CXX'] = 'g++-13'
		elif compiler == 'gcc14':
			os.environ['CC'] = 'gcc-14'
			os.environ['CXX'] = 'g++-14'
		elif compiler == 'gcc15':
			os.environ['CC'] = 'gcc-15'
			os.environ['CXX'] = 'g++-15'
		elif compiler == 'emscripten' or compiler == 'android':
			# Emscripten and the Android NDK toolchain select their own compiler
			return
		else:
			print('Unknown compiler: {}'.format(compiler))
			print('See help with: python make.py -help')
			sys.exit(1)

def get_generator_instance(compiler):
	# Which Visual Studio install to hand CMake, for the one case where CMake cannot find it itself.
	#
	# CMake enumerates the Visual Studio instances the installer reports as complete and released, so
	# a machine whose only install of the asked for version is prerelease, or is not registered as a
	# complete instance, cannot configure at all: the generator reports that it "could not find any
	# instance of Visual Studio". CMake takes a path instead when the version comes with it, which is
	# what this builds. vswhere shows such an install under -all -prerelease and not otherwise, and
	# that difference is also how this recognizes one.
	#
	# Nothing is returned for a released install, so a machine that configures today keeps whichever
	# instance CMake picks for itself rather than having this one put on it.
	majors = {'vs2015': 14, 'vs2017': 15, 'vs2019': 16, 'vs2022': 17, 'vs2026': 18}
	major = majors.get(compiler.replace('-clang', '')) if compiler else None
	if platform.system() != 'Windows' or major is None:
		return None

	program_files = os.environ.get('ProgramFiles(x86)', 'C:\\Program Files (x86)')
	vswhere = os.path.join(program_files, 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
	if not os.path.exists(vswhere):
		return None

	def query(vs_property, hidden):
		command = [vswhere, '-latest', '-version', '[{}.0,{}.0)'.format(major, major + 1),
			'-property', vs_property]
		if hidden:
			# -all is as load bearing as -prerelease: the install this exists for is not listed as
			# a complete instance either, which is the same fact that hides it from CMake
			command += ['-all', '-prerelease']
		try:
			return subprocess.check_output(command).decode("utf-8").strip()
		except (subprocess.CalledProcessError, OSError):
			return ''

	install_path = query('installationPath', True)
	if not install_path or install_path == query('installationPath', False):
		return None	# Nothing is installed, or it is released and CMake finds a release on its own

	install_version = query('installationVersion', True)
	if not install_version:
		return None

	return '{},version={}'.format(install_path.replace('\\', '/'), install_version)

def do_generate_solution(build_dir, cmake_script_dir, args):
	compiler = args.compiler
	cpu = args.cpu
	config = args.config

	is_arm64_cpu = False
	if platform.machine() == 'arm64' or platform.machine() == 'aarch64':
		is_arm64_cpu = True

	if compiler:
		set_compiler_env(compiler, args)

	extra_switches = ['--no-warn-unused-cli']
	extra_switches.append('-DCPU_INSTRUCTION_SET:STRING={}'.format(cpu))
	extra_switches.append('-DCMAKE_CXX_STANDARD:STRING={}'.format(args.cpp_version))

	# Passed either way rather than only when set. A cache variable keeps its value once written, so
	# leaving this off would make -bench sticky: every later build would keep compiling the benchmark
	# until the build directory was cleaned, which is not what dropping the switch looks like it does
	extra_switches.append('-DBUILD_BENCHMARK_EXE:BOOL={}'.format('true' if args.bench else 'false'))
	extra_switches.append('-DBUILD_WC_BENCH:BOOL={}'.format('true' if args.compare_wc else 'false'))
	extra_switches.append('-DBUILD_TBB_BENCH:BOOL={}'.format('true' if args.compare_tbb else 'false'))
	extra_switches.append('-DBUILD_COUNTER_BENCH:BOOL={}'.format('true' if args.counters else 'false'))
	extra_switches.append('-DBUILD_CASCADE_STATS:BOOL={}'.format('true' if args.cascade_stats else 'false'))
	extra_switches.append('-DBUILD_EVICTION_STATS:BOOL={}'.format('true' if args.eviction_stats else 'false'))
	extra_switches.append('-DJOBLET_ISA_LEVEL:STRING={}'.format(args.isa))
	extra_switches.append('-DJOBLET_ANDROID_ARCH:STRING={}'.format(args.android_arch))
	extra_switches.append('-DJOBLET_SANITIZER:STRING={}'.format(args.sanitizer))

	if compiler == 'ios':
		extra_switches.append('-DJOBLET_IOS_BUNDLE_ID:STRING={}'.format(args.ios_bundle_id))
		extra_switches.append('-DJOBLET_IOS_TEAM:STRING={}'.format(args.ios_team or ''))

	if platform.system() == 'Windows' and not is_arm64_cpu:
		if cpu == 'arm64' or cpu == 'arm64ec':
			extra_switches.append('-DIS_CROSS_COMPILING:BOOL=true')

	if platform.system() != 'Windows' and compiler == 'android':
		# The NDK toolchain builds the generic executables, and adb runs them on the device
		android_abis = {'armv7': 'armeabi-v7a', 'arm64': 'arm64-v8a'}
		extra_switches.append('-DANDROID_ABI={}'.format(android_abis[cpu]))
		extra_switches.append('-DANDROID_PLATFORM=android-24')

		# The shared C++ runtime rather than the NDK's static default, because the oneTBB arm is a
		# shared library and two static copies of the runtime in one process is not supported. Every
		# build takes it, so that adding an arm does not change how joblet's own code is linked.
		extra_switches.append('-DANDROID_STL=c++_shared')
		extra_switches.append('-DIS_CROSS_COMPILING:BOOL=true')

	if platform.system() == 'Windows':
		if os.path.sep == '\\':
			# Native Windows
			extra_switches
		else:
			# MSYS2 or Cygwin
			extra_switches.append('-DCMAKE_BUILD_TYPE={}'.format(config.upper()))
	else:
		extra_switches.append('-DCMAKE_BUILD_TYPE={}'.format(config.upper()))

	if platform.system() == 'Darwin' and compiler == 'ios' and args.ci:
		# Disable code signing for CI iOS builds since we just test compilation
		extra_switches.append('-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED=NO')
		extra_switches.append('-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO')

	toolchain = get_toolchain(compiler, cmake_script_dir)
	if toolchain:
		extra_switches.append('-DCMAKE_TOOLCHAIN_FILE={}'.format(toolchain))

	# The build directory is not always one level below the source tree, an iOS build being two
	source_dir = os.path.dirname(cmake_script_dir)

	# Generate IDE solution
	print('Generating build files ...')
	if compiler == 'emscripten':
		cmake_cmd = 'emcmake cmake "{}" -DCMAKE_INSTALL_PREFIX="{}" {}'.format(source_dir, build_dir, ' '.join(extra_switches))
	else:
		cmake_generator = get_generator(compiler, cpu)
		if not cmake_generator:
			print('Using default generator')
		else:
			generator_suffix = ''
			if compiler == 'vs2019-clang' or compiler == 'vs2022-clang' or compiler == 'vs2026-clang':
				extra_switches.append('-T ClangCL')
				generator_suffix = 'Clang CL'

			print('Using generator: {} {}'.format(cmake_generator, generator_suffix))
			extra_switches.append('-G "{}"'.format(cmake_generator))

			# A prerelease install has to be named, CMake's own search not covering one
			generator_instance = get_generator_instance(compiler)
			if generator_instance:
				print('Using instance: {}'.format(generator_instance))
				extra_switches.append('-DCMAKE_GENERATOR_INSTANCE="{}"'.format(generator_instance))

		cmake_arch = get_architecture(compiler, cpu)
		if cmake_arch:
			print('Using architecture: {}'.format(cmake_arch))
			extra_switches.append('-A {}'.format(cmake_arch))

		cmake_cmd = 'cmake "{}" -DCMAKE_INSTALL_PREFIX="{}" {}'.format(source_dir, build_dir, ' '.join(extra_switches))

	result = subprocess.call(cmake_cmd, shell=True)
	if result != 0:
		sys.exit(result)

def do_build(args):
	config = args.config

	print('Building ...')
	cmake_cmd = 'cmake --build .'
	if platform.system() == 'Windows':
		if args.compiler == 'android':
			cmake_cmd += ' --config {}'.format(config)
		else:
			if os.path.sep == '\\':
				# Native Windows
				cmake_cmd += ' --config {} --target INSTALL'.format(config)
			else:
				# MSYS2 or Cygwin
				cmake_cmd += ' --config {} --target install'.format(config)
	elif platform.system() == 'Darwin':
		if args.compiler == 'ios':
			cmake_cmd += ' --config {}'.format(config)

			# Lets Xcode create or renew the provisioning profile that the team signs the app with
			if args.ios_team:
				cmake_cmd += ' -- -allowProvisioningUpdates'
		else:
			cmake_cmd += ' --config {} --target install'.format(config)
	else:
		cmake_cmd += ' --target install'

	result = subprocess.call(cmake_cmd, shell=True)
	if result != 0:
		sys.exit(result)

def do_tests_android(build_dir, args):
	# Switch our working directory to where we built everything
	working_dir = os.path.join(build_dir, 'tests', 'main_android')
	os.chdir(working_dir)

	gradlew_exe = os.path.join(working_dir, 'gradlew.bat')

	# We uninstall first and then install
	if args.config == 'Debug':
		install_cmd = 'uninstallAll installDebug'
	elif args.config == 'Release':
		install_cmd = 'uninstallAll installRelease'

	# Install our app
	test_cmd = '"{}" {}'.format(gradlew_exe, install_cmd)
	result = subprocess.call(test_cmd, shell=True)
	if result != 0:
		sys.exit(result)

	# Execute through ADB
	run_cmd = 'adb shell am start -n "com.joblet.unit_tests/com.joblet.unit_tests.MainActivity" -a android.intent.action.MAIN -c android.intent.category.LAUNCHER'
	result = subprocess.call(run_cmd, shell=True)
	if result != 0:
		sys.exit(result)

	# Restore working directory
	os.chdir(build_dir)

# Where adb puts the executables on the device. A shell user can write and run files here and
# nowhere else that every device has.
k_android_device_dir = '/data/local/tmp/joblet'

def call_adb(adb_args):
	try:
		return subprocess.call(['adb'] + adb_args)
	except OSError:
		print('Failed to run adb, add the Android SDK platform tools to your PATH')
		sys.exit(1)

def push_to_android_device(local_paths):
	for adb_args in [['shell', 'mkdir', '-p', k_android_device_dir], ['push'] + local_paths + [k_android_device_dir]]:
		result = call_adb(adb_args)
		if result != 0:
			sys.exit(result)

def get_android_libraries(bin_dir):
	# The shared C++ runtime, and oneTBB's library when the build has that arm
	return sorted(entry for entry in os.listdir(bin_dir) if entry.endswith('.so'))

def do_tests_adb(build_dir):
	# The suite, its nine variants and the examples, which is what ctest runs on the host. ctest cannot
	# run them here: it starts each test on the host, and these executables run only on the device.
	bin_dir = os.path.join(build_dir, 'bin')
	test_exes = sorted(entry for entry in os.listdir(bin_dir)
		if entry.startswith('joblet_unit_tests') or entry.startswith('joblet_example'))
	if not test_exes:
		print('No test executable found, did you forget to pass -build?')
		sys.exit(1)

	push_to_android_device([os.path.join(bin_dir, entry) for entry in test_exes + get_android_libraries(bin_dir)])

	# Every executable runs even when one fails, as ctest does, so one failure does not hide the others
	failed_exes = []
	for test_exe in test_exes:
		print('Running {} ...'.format(test_exe), flush=True)
		if call_adb(['shell', 'cd {} && LD_LIBRARY_PATH=. ./{}'.format(k_android_device_dir, test_exe)]) != 0:
			failed_exes.append(test_exe)

	print('{} of {} test executables passed'.format(len(test_exes) - len(failed_exes), len(test_exes)))
	if failed_exes:
		print('Failed: {}'.format(', '.join(failed_exes)))
		sys.exit(1)

def do_tests_cmake(args):
	ctest_cmd = 'ctest --output-on-failure --parallel {}'.format(args.num_threads)

	if platform.system() == 'Windows' or platform.system() == 'Darwin':
		ctest_cmd += ' -C {}'.format(args.config)
	if args.tests_matching:
		ctest_cmd += ' --tests-regex {}'.format(args.tests_matching)

	result = subprocess.call(ctest_cmd, shell=True)
	if result != 0:
		sys.exit(result)

def do_tests(build_dir, args):
	print('Running unit tests ...')

	if args.compiler == 'android':
		if platform.system() == 'Windows':
			do_tests_android(build_dir, args)
		else:
			do_tests_adb(build_dir)
	else:
		do_tests_cmake(args)

def find_ios_device(args):
	# A device the caller named is used as it is, and devicectl refuses it if it is not there
	if args.ios_device:
		return args.ios_device

	devices_filename = os.path.join(os.getcwd(), 'ios_devices.json')
	result = subprocess.call(['xcrun', 'devicectl', 'list', 'devices', '--quiet', '--json-output', devices_filename])
	if result != 0:
		sys.exit(result)

	with open(devices_filename, 'r') as devices_file:
		devices = json.load(devices_file)['result']['devices']

	# A transport says the device is reachable. The tunnel state does not: devicectl closes an idle
	# tunnel and opens it again on the next command, so a reachable device often reads disconnected.
	connected = [device for device in devices
		if device['hardwareProperties'].get('platform') == 'iOS'
		and device['hardwareProperties'].get('reality') == 'physical'
		and device['connectionProperties'].get('pairingState') == 'paired'
		and 'transportType' in device['connectionProperties']]

	# Picking one of several would run the benchmarks on a machine the caller did not choose
	if len(connected) != 1:
		print('Found {} connected iOS devices, name one with -ios_device'.format(len(connected)))
		sys.exit(1)

	return connected[0]['hardwareProperties']['udid']

def do_run_bench_ios(build_dir, benchmark_output_filename, args):
	app_path = os.path.join(build_dir, 'bench', 'main_ios', '{}-iphoneos'.format(args.config), 'joblet_bench.app')
	if not os.path.exists(app_path):
		print('Benchmark app not found, did you forget to pass -bench -build?')
		sys.exit(1)

	device = find_ios_device(args)
	print('Using iOS device: {}'.format(device))

	result = subprocess.call(['xcrun', 'devicectl', 'device', 'install', 'app', '--quiet', '--device', device, app_path])
	if result != 0:
		sys.exit(result)

	# --console holds devicectl until the app exits, which bench/main_ios/main.mm does once the report
	# is written, and shows Google Benchmark's console output as it runs. The app writes its report to
	# its Documents directory, since devicectl cannot name a path inside the app's container.
	bench_cmd = ['xcrun', 'devicectl', 'device', 'process', 'launch', '--device', device,
		'--console', '--terminate-existing', args.ios_bundle_id]

	if args.bench_filter:
		bench_cmd.append('--benchmark_filter={}'.format(args.bench_filter))

	result = subprocess.call(bench_cmd)
	if result != 0:
		sys.exit(result)

	# A report left from an earlier run would read as this run's output if the copy below failed
	if os.path.exists(benchmark_output_filename):
		os.remove(benchmark_output_filename)

	result = subprocess.call(['xcrun', 'devicectl', 'device', 'copy', 'from', '--quiet', '--device', device,
		'--domain-type', 'appDataContainer', '--domain-identifier', args.ios_bundle_id,
		'--source', 'Documents/benchmark_results.json', '--destination', benchmark_output_filename])
	if result != 0:
		sys.exit(result)

def do_run_bench_android(build_dir, benchmark_output_filename, args):
	bin_dir = os.path.join(build_dir, 'bin')
	bench_exe = os.path.join(bin_dir, 'joblet_bench')
	if not os.path.exists(bench_exe):
		print('Benchmark executable not found, did you forget to pass -bench -build?')
		sys.exit(1)

	push_to_android_device([os.path.join(bin_dir, entry) for entry in ['joblet_bench'] + get_android_libraries(bin_dir)])

	# adb shell joins its arguments into one command for the shell on the device, so a filter has to
	# be quoted for that shell: it is a regex, and | ( ) are what a filter is made of
	device_output_filename = '{}/benchmark_results.json'.format(k_android_device_dir)
	bench_cmd = 'cd {} && LD_LIBRARY_PATH=. ./joblet_bench --benchmark_out={} --benchmark_out_format=json'.format(
		k_android_device_dir, device_output_filename)
	if args.bench_filter:
		bench_cmd += ' ' + shlex.quote('--benchmark_filter={}'.format(args.bench_filter))

	# A report left from an earlier run would read as this run's output if a step below failed
	call_adb(['shell', 'rm', '-f', device_output_filename])
	if os.path.exists(benchmark_output_filename):
		os.remove(benchmark_output_filename)

	result = call_adb(['shell', bench_cmd])
	if result != 0:
		sys.exit(result)

	result = call_adb(['pull', device_output_filename, benchmark_output_filename])
	if result != 0:
		sys.exit(result)

def do_run_bench(build_dir, args):
	if args.compiler == 'android' and platform.system() == 'Windows':
		return	# Not supported

	print('Running benchmark ...')

	benchmark_output_filename = os.path.join(build_dir, 'benchmark_results.json')

	if args.compiler == 'ios':
		bench_exe = 'joblet_bench'
		do_run_bench_ios(build_dir, benchmark_output_filename, args)
	elif args.compiler == 'android':
		bench_exe = 'joblet_bench'
		do_run_bench_android(build_dir, benchmark_output_filename, args)
	else:
		if platform.system() == 'Windows':
			bench_exe = os.path.join(os.getcwd(), 'bin/joblet_bench.exe')
		else:
			bench_exe = os.path.join(os.getcwd(), 'bin/joblet_bench')

		if not os.path.exists(bench_exe):
			print('Benchmark executable not found, did you forget to pass -bench -build?')
			sys.exit(1)

		# An argument list rather than a shell string, unlike everything else here, because a benchmark
		# filter is a regex: bench.sh's own passes | ( ) and a leading -, all of which the shell would eat
		bench_cmd = [bench_exe, '--benchmark_out={}'.format(benchmark_output_filename), '--benchmark_out_format=json']

		if args.bench_filter:
			bench_cmd.append('--benchmark_filter={}'.format(args.bench_filter))

		result = subprocess.call(bench_cmd)
		if result != 0:
			sys.exit(result)

	# A filter that matches nothing is not an error to Google Benchmark: it warns on stderr, exits
	# zero, and leaves the report file truncated to empty having opened it before it gave up. That
	# looks exactly like a successful run from here, and a filter typo is the overwhelmingly likely
	# cause, so the empty report is what says so. bench/report.py guards the same case for the same
	# reason.
	ran_something = False
	try:
		with open(benchmark_output_filename, 'r') as benchmark_output_file:
			ran_something = len(json.load(benchmark_output_file).get('benchmarks', [])) != 0
	except (IOError, OSError, ValueError):
		pass

	if not ran_something:
		if args.bench_filter:
			print('No benchmark matched -bench_filter {}, and names end in \'/manual_time\', so one anchored with $ will not match'.format(args.bench_filter))
		else:
			print('No benchmark ran and none was filtered out, so {} registered none'.format(os.path.basename(bench_exe)))
		sys.exit(1)

if __name__ == "__main__":
	# When the output goes to a pipe (for example on CI), Python keeps its output in a buffer.
	# Write each line immediately: our messages then come before the output of the commands that we run.
	if hasattr(sys.stdout, 'reconfigure'):
		sys.stdout.reconfigure(line_buffering=True)

	args = parse_argv()

	# An iOS or Android build goes to a directory of its own inside build/. It uses another generator
	# or toolchain, and CMake refuses to change either in a configured directory, so sharing build/
	# would make a device build and a host build clean each other away.
	build_dir = os.path.join(os.getcwd(), 'build')
	if args.compiler == 'ios' or args.compiler == 'android':
		build_dir = os.path.join(build_dir, args.compiler)
	cmake_script_dir = os.path.join(os.getcwd(), 'cmake')

	is_clean_requested = args.clean or args.clean_only
	if is_clean_requested and os.path.exists(build_dir):
		print('Cleaning previous build ...')
		shutil.rmtree(build_dir)

	if args.clean_only:
		sys.exit(0)

	if not os.path.exists(build_dir):
		os.makedirs(build_dir)

	os.chdir(build_dir)

	print('Using config: {}'.format(args.config))
	print('Using cpu: {}'.format(args.cpu))
	if args.compiler:
		print('Using compiler: {}'.format(args.compiler))
	if args.sanitizer != 'none':
		print('Using sanitizer: {}'.format(args.sanitizer))
	print('Using C++-{}'.format(args.cpp_version))
	print('Using {} threads'.format(args.num_threads))

	# Make sure 'make' runs with all available cores
	os.environ['MAKEFLAGS'] = '-j{}'.format(args.num_threads)

	do_generate_solution(build_dir, cmake_script_dir, args)

	if args.build:
		do_build(args)

	if args.unit_test:
		do_tests(build_dir, args)

	if args.run_bench:
		do_run_bench(build_dir, args)

	sys.exit(0)
