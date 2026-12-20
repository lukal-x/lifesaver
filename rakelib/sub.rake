# Replace a literal string in one file. Literal (no regex), every occurrence, and
# it reports how many it replaced. Decides nothing else.
#
#   rake "sub[projects/quiz_api/README.md, quiz_app_server, quiz_api]"
require "fileutils"
SUB_ROOT = File.expand_path("..", __dir__)
desc "Replace a literal string in one file: sub[path, old, new]"
task :sub, [:path, :old, :new] do |t, args|
  rel = args[:path].to_s.strip
  old = args[:old].to_s
  new = args[:new].to_s
  abort "usage: rake \"sub[path, old, new]\"" if rel.empty?
  abort "old string must not be empty" if old.empty?
  file = File.expand_path(rel, SUB_ROOT)
  abort "outside the repo: #{file}" unless file.start_with?("#{SUB_ROOT}/")
  abort "no such file: #{rel}" unless File.file?(file)
  text = File.read(file)
  count = text.scan(old).size
  abort "no occurrence of #{old.inspect} in #{rel}" if count.zero?
  File.write(file, text.gsub(old, new))
  puts "#{rel}: #{count} replacement(s)"
end
