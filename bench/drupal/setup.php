<?php
// 200 articles with body text, tags and comments-off; front page lists them.
use Drupal\node\Entity\Node;
use Drupal\taxonomy\Entity\Term;
mt_srand(42);
$words = explode(' ', 'lorem ipsum dolor sit amet consectetur adipiscing elit sed do eiusmod tempor incididunt ut labore et dolore magna aliqua enim ad minim veniam quis nostrud exercitation ullamco laboris nisi aliquip ex ea commodo consequat');
$w = fn($n) => implode(' ', array_map(fn() => $words[mt_rand(0, count($words) - 1)], range(1, $n)));
$tids = [];
for ($i = 0; $i < 30; $i++) { $t = Term::create(['vid' => 'tags', 'name' => "tag$i " . $w(1)]); $t->save(); $tids[] = $t->id(); }
for ($i = 0; $i < 200; $i++) {
  $paras = ''; for ($p = 0; $p < 6; $p++) $paras .= '<p>' . $w(80) . '</p>';
  Node::create(['type' => 'article', 'title' => ucfirst($w(6)), 'body' => ['value' => $paras, 'format' => 'basic_html'],
    'field_tags' => array_map(fn() => ['target_id' => $tids[mt_rand(0, 29)]], range(1, 4)), 'promote' => 1, 'status' => 1, 'uid' => 1])->save();
}
echo "created nodes\n";
