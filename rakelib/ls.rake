# List a directory. A seat with no shell cannot otherwise tell "missing" from
# "is a directory" — `rake read` refuses both with the same message.
#
#   rake ls
#   rake ls[projects/quiz_app]
#   rake ls[/home/user1/.local/share/mise/installs]
#
# Prints names, directories with a trailing slash, dotfiles included on request.
desc "List a directory: rake ls[path] (default: repo root, depth 1)"
task :ls, [:path] do |t, args|
  root = File.expand_path("..", __dir__)
  target = File.expand_path(args[:path].to_s.empty? ? root : args[:path], root)
  abort "not a directory: #{target}" unless Dir.exist?(target)

  show_hidden = args.extras.map(&:to_s).include?("all")
  entries = Dir.children(target).sort
  entries = entries.reject { |e| e.start_with?(".") } unless show_hidden

  puts "#{target}/  (#{entries.size} entries)"
  entries.each do |e|
    full = File.join(target, e)
    if File.directory?(full)
      puts "  #{e}/"
    elsif File.symlink?(full)
      puts "  #{e} -> #{File.readlink(full)}"
    else
      puts "  #{e}  (#{File.size(full)} b)"
    end
  end
end
