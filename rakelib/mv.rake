# Rename / move one path inside the repo. A seat has no shell, so `mv` is out of
# reach; this is the one thing this task does and nothing else. It is not a shell
# passthrough: it takes exactly two paths, both inside the repo root, and calls
# FileUtils.mv.
#
#   rake "mv[projects/quiz_app_server, projects/quiz_api]"
#
# jj tracks the working copy automatically, so the move shows up as renames on the
# next snapshot. Empty directories are not versioned either way.
require "fileutils"
MV_ROOT = File.expand_path("..", __dir__)
desc "Move or rename one path inside the repo: mv[from, to]"
task :mv, [:from, :to] do |t, args|
  from = args[:from].to_s.strip
  to = args[:to].to_s.strip
  abort "usage: rake \"mv[from, to]\"  (both relative to the repo root)" if from.empty? || to.empty?
  src = File.expand_path(from, MV_ROOT)
  dst = File.expand_path(to, MV_ROOT)
  [src, dst].each do |p|
    abort "outside the repo: #{p}" unless p == MV_ROOT || p.start_with?("#{MV_ROOT}/")
  end
  abort "no such path: #{from}" unless File.exist?(src)
  abort "destination already exists: #{to}" if File.exist?(dst)
  abort "destination directory does not exist: #{File.dirname(to)}" unless Dir.exist?(File.dirname(dst))
  FileUtils.mv(src, dst)
  puts "moved #{from} -> #{to}"
end
