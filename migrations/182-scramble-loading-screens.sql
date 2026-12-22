-- Scramble: Tetra Pier (1291) and Scramble: Stockpile (1307) had each other's loading screen.
UPDATE map_game_info SET entry_background_image_res_id = 5715 WHERE map_game_id = 1291;
UPDATE map_game_info SET entry_background_image_res_id = 5716 WHERE map_game_id = 1307;
