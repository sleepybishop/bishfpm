use strict;
use warnings;
use Test::More;
use t::Util;

my ($err, $out, $status) = run_prog('./t/00util/bench_genitor');
is $status, 0, 'paired Stage 1 benchmark completes';
is $err, '', 'benchmark has no diagnostics';
if ($status) {
    done_testing();
    exit;
}
my ($header, @rows) = split /\n/, $out;
my @fields = split /,/, $header;
my %results;
for my $line (@rows) {
    my %row;
    @row{@fields} = split /,/, $line;
    $results{$row{store}}{$row{workload}}[$row{inheritance}] = \%row;
}
is scalar(@rows), 20, 'two stores, five workloads and two modes';
for my $store (qw(ss fss)) {
    subtest $store => sub {
        my $r = $results{$store};
        for my $name (qw(short_shift long_shift rotation overlap overlap_subsumption)) {
            my ($off, $on) = @{$r->{$name}};
            for my $field (qw(bursts events candidates)) {
                is $on->{$field}, $off->{$field}, "$name has matching $field";
            }
            ok $off->{events_per_second} > 0 && $on->{events_per_second} > 0,
                "$name reports throughput in both modes";
        }
        my ($off, $on) = @{$r->{short_shift}};
        cmp_ok $on->{recall}, '>', $off->{recall}, 'more finite bursts detected';
        cmp_ok $on->{mean_first_ms}, '<', $off->{mean_first_ms}, 'earlier first alert';
        is $on->{redundant_alerts}, 0, 'no duplicate short-burst alerts';
        is $r->{rotation}[1]{core_recall}, $r->{rotation}[0]{core_recall},
            'Stage 1 filters rare rotating fields in both modes';
        cmp_ok $r->{long_shift}[1]{mean_core_ms}, '<', $r->{long_shift}[0]{mean_core_ms},
            'the shared core alerts earlier after a sustained shift';
        cmp_ok $r->{overlap_subsumption}[1]{redundant_alerts}, '<',
            $r->{overlap}[1]{redundant_alerts}, 'subset suppression reduces repeat alerts';
    };
}
done_testing();
