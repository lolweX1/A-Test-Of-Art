public static String route(int[][] trieMatrix, String[] gateways, String packetBits) {
    String lastFound = "DROP";
    int row = 0;
    for (int i = 0; i < packetBits.length(); i++) {
        int get_row = Integer.parseInt(packetBits.substring(i, i+1));
        int trie = trieMatrix[row][get_row];
        if (trie < 0 || trie >= gateways.length) {
            return lastFound;
        }
        String value_of_row = gateways[trie];
        if (value_of_row != null) {
            lastFound = value_of_row;
        }
        row = trie;
    }
    return lastFound;
}