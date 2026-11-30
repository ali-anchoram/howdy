inih_cpp = dependency('INIReader', fallback: ['inih', 'INIReader_dep'])
libevdev = dependency('libevdev')
libpam = meson.get_compiler('cpp').find_library('pam')
threads = dependency('threads')

# Translations
subdir('po')

# Paths
paths_h = configure_file(
	input: 'paths.hh.in',
	output: 'paths.hh',
	configuration: pam_module_conf_data
)

pamdir = get_option('pam_dir') != '' ? get_option('pam_dir') : join_paths(get_option('prefix'), get_option('libdir'), 'security')

shared_library(
	'pam_howdy',
	'main.cc',
	'enter_device.cc',
	dependencies: [
		libpam,
		inih_cpp,
		threads,
		libevdev,
	],
	link_depends: [
		paths_h,
	],
	install: true,
	install_dir: pamdir,
	install_tag: 'pam_module',
	name_prefix: ''
)

dlib = dependency('dlib-1', required: false)
if not dlib.found()
	dlib = dependency('dlib', method: 'cmake', modules: ['dlib::dlib'])
endif
opencv = dependency('opencv5', 'opencv4')
json = dependency('json-c')
executable(
	'face-worker',
	'face_worker.cc',
	paths_h,
	dependencies: [dlib, opencv, json, inih_cpp, threads],
	install: true,
	install_dir: matcher_dir,
	install_tag: 'pam_module',
)

matcher_process_test = executable('matcher-process-test',
	'matcher_process_test.cc',
	dependencies: threads,
)
test('matcher process', matcher_process_test, timeout: 10)

face_templates_test = executable('face-templates-test',
	'face_templates_test.cc',
	dependencies: json,
)
test('face templates', face_templates_test)
