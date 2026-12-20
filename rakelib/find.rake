# Find a literal string in the repo's files. A seat has no shell, so `grep` is out
# of reach; this does that one thing: walk the named path (default: repo root) and
# print path:line: the line, skipping build/vendor directories and binaries.
#
#   rake "find[quiz_app_server]"
#   rake "find[quiz_app_server, projects/quiz_api]"
#
# Literal, case-sensitive, no regex. It decides nothing; it only reports.
FIND_ROOT = File.expand_path("..", __dir__)
FIND_SKIP = %w[.git .jj node_modules target build .dart_tool .gradle .venv
               __pycache__ .beads .claude .omc .omo .codegraph .serena].freeze
desc "Find a literal string in repo files: find[text, path]"
task :find, [:text, :path] do |t, args|
  needle = args[:text].to_s
  abort "usage: rake \"find[text, path]\"  (path defaults to the repo root)" if needle.empty?
  base = File.expand_path(args[:path].to_s.empty? ? FIND_ROOT : args[:path], FIND_ROOT)
  abort "no such path: #{args[:path]}" unless File.exist?(base)
  files = File.file?(base) ? [base] : Dir.glob(File.join(base, "**", "*"), File::FNM_DOTMATCH)
  hits = 0
  files.sort.each do |f|
    next unless File.file?(f) && !File.symlink?(f)
    rel = f.delete_prefix("#{FIND_ROOT}/")
    next if rel.split("/").any? { |part| FIND_SKIP.include?(part) }
    text = File.binread(f)
    next if text.include?("\0")
    text.force_encoding("UTF-8").scrub("?")
    text.each_line.with_index(1) do |line, n|
      next unless line.include?(needle)
      puts "#{rel}:#{n}: #{line.strip}"
      hits += 1
    end
  end
  puts "#{hits} hit(s) for #{needle.inspect}"
end
