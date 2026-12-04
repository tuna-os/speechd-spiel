test_segment = executable('test-segment', 'test-segment.c',
  link_with: segment, dependencies: glib)
test('segment', test_segment, suite: 'unit')

python = find_program('python3', required: false)
run_speechd = find_program('run-speechd.sh')
if python.found()
  test('speechd', run_speechd,
    args: [sd_spiel.full_path(), meson.project_source_root() / 'data' / 'spiel.conf',
           meson.current_source_dir() / 'speechd_client_test.py'],
    depends: sd_spiel,
    suite: 'integration',
    timeout: 300,
    is_parallel: false)
endif
