desc "Pass through to bd: bd[q, TITLE], bd[list], bd[show ID], bd[close ID], bd[remember ...]"
task :bd, [:cmd] do |t, args|
  require "open3"
  words = args[:cmd].to_s.split(/\s+/).reject(&:empty?)
  abort "usage: rake bd[<bd args>]" if words.empty?
  out, status = Open3.capture2e("bd", *words, *args.extras)
  puts out unless out.empty?
  abort "bd exited #{status.exitstatus}" unless status.success?
end
