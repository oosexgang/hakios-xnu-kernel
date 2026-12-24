# shellcheck shell=bash
# What the scripts use of Linux's command line and macOS does not have, each defined only where it is missing. Sourced:
#
#   source "$TOP/scripts/compat.sh"
#
# In perl, which both systems have. Only the forms the scripts use are there; another is refused, not guessed at.

# sha256sum [-c] [--quiet] [--status] [FILE...]
# (newer versions of macOS have one by that name, BSD's, which checks no list: asked by what it does)
if ! echo "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855  /dev/null" |
	command sha256sum -c --quiet - > /dev/null 2>&1; then
	sha256sum() { shasum -a 256 "$@"; }
fi

# nproc
if ! command -v nproc > /dev/null; then
	nproc() { getconf _NPROCESSORS_ONLN; }
fi

# timeout SECONDS COMMAND...: 124 when it ran out, as coreutils' says it
if ! command -v timeout > /dev/null; then
	timeout() {
		perl -e '
			my $seconds = shift;
			$seconds =~ /^\d+(\.\d+)?$/ or die "timeout: $seconds: not a number of seconds\n";
			my $child = fork() // die "timeout: $!\n";
			if (!$child) { exec { $ARGV[0] } @ARGV; print STDERR "timeout: $ARGV[0]: $!\n"; exit 127 }
			$SIG{ALRM} = sub { kill "TERM", $child; waitpid $child, 0; exit 124 };
			use Time::HiRes "alarm";
			alarm $seconds;
			waitpid $child, 0;
			exit($? & 127 ? 128 + ($? & 127) : $? >> 8);
		' -- "$@"
	}
fi

# flock [-n | -w SECONDS] DESCRIPTOR
# flock [-n | -w SECONDS] FILE COMMAND...       1 when somebody else has the lock
if ! command -v flock > /dev/null; then
	flock() {
		perl -e '
			use Fcntl ":flock";
			my $wait;
			if ($ARGV[0] eq "-n") { shift; $wait = 0 }
			elsif ($ARGV[0] eq "-w") { shift; $wait = shift }
			$ARGV[0] =~ /^-/ and die "flock: $ARGV[0]: not an option this one has (scripts/compat.sh)\n";
			my ($what, @command) = @ARGV;
			my $file;
			if (@command) { open($file, ">>", $what) or die "flock: $what: $!\n" }
			else { open($file, ">&=", $what) or open($file, "<&=", $what) or die "flock: $what: $!\n" }
			if (!defined $wait) { flock($file, LOCK_EX) or die "flock: $!\n" }
			else {
				my $tries = $wait * 10;
				until (flock($file, LOCK_EX | LOCK_NB)) { $tries-- > 0 or exit 1; select undef, undef, undef, 0.1 }
			}
			@command or exit 0;
			# (held by this process while the command runs, not by what the command leaves behind)
			my $status = system { $command[0] } @command;
			exit($status == -1 ? 127 : $status & 127 ? 128 + ($status & 127) : $status >> 8);
		' -- "$@"
	}
fi

# sed_inplace SED'S-ARGUMENTS... FILE: sed -i, whose argument GNU's takes in the same word and BSD's in the next. Asked of
# the sed itself: a Mac may well have GNU's before its own on the PATH.
sed_inplace() {
	if sed --version > /dev/null 2>&1; then sed -i "$@"; else sed -i '' "$@"; fi
}
