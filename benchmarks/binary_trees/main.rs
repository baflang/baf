struct Node {
    left: Option<Box<Node>>,
    right: Option<Box<Node>>,
}

fn make_tree(depth: i64) -> Box<Node> {
    if depth > 0 {
        Box::new(Node {
            left: Some(make_tree(depth - 1)),
            right: Some(make_tree(depth - 1)),
        })
    } else {
        Box::new(Node {
            left: None,
            right: None,
        })
    }
}

fn check_tree(n: &Node) -> i64 {
    match (&n.left, &n.right) {
        (Some(left), Some(right)) => 1 + check_tree(left) + check_tree(right),
        _ => 1,
    }
}

fn main() {
    let min_depth: i64 = 4;
    let max_depth: i64 = 15;
    let stretch_depth = max_depth + 1;

    let stretch_tree = make_tree(stretch_depth);
    println!(
        "stretch tree of depth {}\t check: {}",
        stretch_depth,
        check_tree(&stretch_tree)
    );
    drop(stretch_tree);

    let long_lived = make_tree(max_depth);

    let mut depth = min_depth;
    while depth <= max_depth {
        let iterations = 1i64 << (max_depth - depth + min_depth);
        let mut check: i64 = 0;
        for _ in 0..iterations {
            let t = make_tree(depth);
            check += check_tree(&t);
        }
        println!("{}\t trees of depth {}\t check: {}", iterations, depth, check);
        depth += 2;
    }

    println!(
        "long lived tree of depth {}\t check: {}",
        max_depth,
        check_tree(&long_lived)
    );
}
