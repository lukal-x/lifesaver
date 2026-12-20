# Create one directory inside the repo (with parents). A seat has no shell, so
# `mkdir` is out of reach; this does that one thing. Refuses paths outside the repo.
#
#   rake "mkdir[projects/quiz_gateway]"
#
# Empty directories are not versioned by jj; this only makes the directory.
require "fileutils"
MKDIR_ROOT = File.expand_path("..", __dir__)
desc "Create a directory inside the repo: mkdir[path]"
task :mkdir, [:path] do |t, args|
  rel = args[:path].to_s.strip
  abort "usage: rake \"mkdir[path]\"" if rel.empty?
  dir = File.expand_path(rel, MKDIR_ROOT)
  abort "outside the repo: #{dir}" unless dir.start_with?("#{MKDIR_ROOT}/")
  abort "already exists: #{rel}" if File.exist?(dir)
  FileUtils.mkdir_p(dir)
  puts "created #{rel}"
end
